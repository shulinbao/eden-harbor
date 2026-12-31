// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <optional>

#include "common/common_types.h"
#include "common/fs/file.h"
#include "common/fs/path_util.h"
#include "common/logging.h"
#include <ranges>
#include "common/stb.h"
#include "common/string_util.h"
#include "common/swap.h"
#include "core/constants.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_event.h"
#include "core/file_sys/content_archive.h"
#include "core/file_sys/control_metadata.h"
#include "core/file_sys/nca_metadata.h"
#include "core/file_sys/patch_manager.h"
#include "core/file_sys/registered_cache.h"
#include "core/hle/service/acc/acc.h"
#include "core/hle/service/acc/async_context.h"
#include "core/hle/service/acc/errors.h"
#include "core/hle/service/acc/nintendo_account_oauth.h"
#include "core/hle/service/acc/oauth_procedure.h"
#include "core/hle/service/acc/openpak_account.h"
#include "core/hle/service/acc/openpak_async.h"
#include "core/hle/service/acc/profile_manager.h"
#include "core/hle/service/cmif_serialization.h"
#include "core/hle/service/glue/glue_manager.h"
#include "core/hle/service/server_manager.h"
#include "core/loader/loader.h"
#include "core/openpak/account.h"
#include "core/openpak/platform.h"
#include "core/openpak/session.h"

namespace Service::Account {

// Thumbnails are hard coded to be at least this size
constexpr std::size_t THUMBNAIL_SIZE = 0x24000;

static std::filesystem::path GetImagePath(const Common::UUID& uuid) {
    return Common::FS::GetEdenPath(Common::FS::EdenPath::NANDDir) /
           std::format("system/save/8000000000000010/su/avators/{}.jpg", uuid.FormattedString());
}

static void JPGToMemory(void* context, void* data, int len) {
    std::vector<u8>* jpg_image = static_cast<std::vector<u8>*>(context);
    unsigned char* jpg = static_cast<unsigned char*>(data);
    jpg_image->insert(jpg_image->end(), jpg, jpg + len);
}

static void SanitizeJPEGImageSize(std::vector<u8>& image) {
    constexpr std::size_t max_jpeg_image_size = 0x20000;
    constexpr int profile_dimensions = 256;
    int original_width, original_height, color_channels;

    const auto plain_image =
        stbi_load_from_memory(image.data(), static_cast<int>(image.size()), &original_width,
                              &original_height, &color_channels, STBI_rgb);

    // Resize image to match 256*256
    if (original_width != profile_dimensions || original_height != profile_dimensions) {
        // Use vector instead of array to avoid overflowing the stack
        std::vector<u8> out_image(profile_dimensions * profile_dimensions * STBI_rgb);
        stbir_resize_uint8_srgb(plain_image, original_width, original_height, 0, out_image.data(),
                                profile_dimensions, profile_dimensions, 0, STBI_rgb, 0,
                                STBIR_FILTER_BOX);
        image.clear();
        if (!stbi_write_jpg_to_func(JPGToMemory, &image, profile_dimensions, profile_dimensions,
                                    STBI_rgb, out_image.data(), 0)) {
            LOG_ERROR(Service_ACC, "Failed to resize the user provided image.");
        }
    }

    image.resize((std::min)(image.size(), max_jpeg_image_size));
}

// The real OpenPak BaaS id_token for `uid`, as raw bytes; the stock zero-filled 0x100 cache when
// OpenPak is off, so local accounts keep working without a console server.
static std::vector<u8> IdTokenBytes(const std::string& uid) {
    if (!OpenPak::Session::Enabled()) {
        return std::vector<u8>(0x100, u8{0});
    }
    const std::string token = OpenPak::Session::IdToken(uid);
    return std::vector<u8>(token.begin(), token.end());
}

// Write the id_token into the guest buffer with zeros after it: the guest reads the cache as a
// C string and sends the whole buffer to its server, so writing only the token leaves stale bytes
// behind and the login is refused as "not proven" (2306-08xx). Mirrors Harbor's LoadIdTokenCache.
static void WriteIdTokenCache(HLERequestContext& ctx, const std::vector<u8>& token_bytes) {
    std::vector<u8> buffer(ctx.GetWriteBufferSize());
    const size_t n = std::min(token_bytes.size(), buffer.size());
    std::memcpy(buffer.data(), token_bytes.data(), n);
    ctx.WriteBuffer(buffer.data(), buffer.size());
}

// The online identity (Network Service Account id) for `uid`; the local profile hash when OpenPak
// is off or the user has no sign-in, matching the stock behavior.
static u64 EffectiveNsaId(const std::string& uid, u64 fallback) {
    if (!OpenPak::Session::Enabled()) {
        return fallback;
    }
    const u64 nsa_id = OpenPak::Session::NetworkServiceAccountId(uid);
    return nsa_id != 0 ? nsa_id : fallback;
}

// [Harbor] The Nintendo Account behind a linked user, under the account module's rule for
// IAdministrator 250 and the user-resource commands 120/136: the active user, linked. This is
// also the account whose country the game sends online for its player flag (MK8D, SMM2).
static Result NintendoAccountOf(const Common::UUID& user,
                                std::optional<OpenPakAccount::NintendoAccountInfo>& out) {
    out.reset();
    if (!OpenPakAccount::IsActiveLinked(user)) {
        return ResultNetworkServiceAccountUnavailable;
    }
    out = OpenPakAccount::NintendoAccount(OpenPakAccount::UidString(user));
    if (!out) {
        return ResultNetworkServiceAccountUnavailable;
    }
    // A login reply with no links.nintendoAccount.id: firmware's answer for a linked
    // registration holding id 0.
    return out->id != 0 ? ResultSuccess : ResultNintendoAccountIdUnavailable;
}

static void PushResult(HLERequestContext& ctx, Result result) {
    IPC::ResponseBuilder rb{ctx, 2};
    rb.Push(result);
}

// The IAsyncContext acc returns from EnsureIdTokenCacheAsync: it runs the OpenPak sign-in
// (Session::EnsureAsync) on a worker thread and signals completion when done. When OpenPak is off
// it completes at once, preserving the stock behavior.
class EnsureTokenIdCacheAsyncInterface final : public IAsyncContext {
public:
    explicit EnsureTokenIdCacheAsyncInterface(Core::System& system_, std::string uid)
        : IAsyncContext{system_}, uid{std::move(uid)} {
        if (!OpenPak::Session::Enabled()) {
            MarkComplete();
        }
    }
    ~EnsureTokenIdCacheAsyncInterface() override = default;

    // Kick off the sign-in exactly once. The completion callback only keeps a weak reference: the
    // sign-in can finish long after the emulation was stopped, and a strong reference would keep
    // this context (and its kernel event) alive past kernel teardown - closing the event then
    // locked a destroyed mutex and aborted the app. Without the strong reference the context dies
    // with the old session and a late callback is simply a no-op.
    void Start() {
        if (is_complete.load() || started.exchange(true)) {
            return;
        }
        std::weak_ptr<EnsureTokenIdCacheAsyncInterface> self =
            std::static_pointer_cast<EnsureTokenIdCacheAsyncInterface>(shared_from_this());
        OpenPak::Session::EnsureAsync(uid, [self](bool /*ok*/) {
            if (auto context = self.lock()) {
                context->MarkComplete();
            }
        });
    }

    void LoadIdTokenCache(HLERequestContext& ctx) {
        LOG_DEBUG(Service_ACC, "called");

        const std::vector<u8> token_bytes = IdTokenBytes(uid);
        WriteIdTokenCache(ctx, token_bytes);

        IPC::ResponseBuilder rb{ctx, 3};
        rb.Push(ResultSuccess);
        rb.Push<u32>(static_cast<u32>(token_bytes.size()));
    }

protected:
    bool IsComplete() const override {
        return is_complete.load();
    }

    void Cancel() override {}

    Result GetResult() const override {
        return ResultSuccess;
    }

private:
    std::string uid;
    std::atomic<bool> started{false};
};

class IManagerForSystemService final : public ServiceFramework<IManagerForSystemService> {
public:
    explicit IManagerForSystemService(Core::System& system_, Common::UUID uuid,
                                      std::shared_ptr<OpenPak::AsyncWorker> worker_)
        : ServiceFramework{system_, "IManagerForSystemService"},
          ensure_token_id{std::make_shared<EnsureTokenIdCacheAsyncInterface>(system_,
                                                                            uuid.RawString())},
          account_id{uuid}, worker{std::move(worker_)} {
        // clang-format off
        static const FunctionInfo functions[] = {
            {0, D<&IManagerForSystemService::CheckAvailability>, "CheckAvailability"},
            {1, D<&IManagerForSystemService::GetAccountId>, "GetAccountId"},
            {2, &IManagerForSystemService::EnsureIdTokenCacheAsync, "EnsureIdTokenCacheAsync"},
            {3, &IManagerForSystemService::LoadIdTokenCacheDeprecated, "LoadIdTokenCacheDeprecated"}, // 19.0.0+
            {4, &IManagerForSystemService::LoadIdTokenCache, "LoadIdTokenCache"}, // 19.0.0+
            {100, nullptr, "SetSystemProgramIdentification"},
            {101, nullptr, "RefreshNotificationTokenAsync"}, // 7.0.0+
            {110, nullptr, "GetServiceEntryRequirementCache"}, // 4.0.0+
            {111, nullptr, "InvalidateServiceEntryRequirementCache"}, // 4.0.0+
            {112, nullptr, "InvalidateTokenCache"}, // 4.0.0 - 6.2.0
            {113, nullptr, "GetServiceEntryRequirementCacheForOnlinePlay"}, // 6.1.0+
            {120, &IManagerForSystemService::GetNintendoAccountId, "GetNintendoAccountId"},
            {121, nullptr, "CalculateNintendoAccountAuthenticationFingerprint"}, // 9.0.0+
            {130, nullptr, "GetNintendoAccountUserResourceCache"},
            {131, &IManagerForSystemService::RefreshUserResourceAsync, "RefreshNintendoAccountUserResourceCacheAsync"},
            {132, nullptr, "RefreshNintendoAccountUserResourceCacheAsyncIfSecondsElapsed"},
            {133, nullptr, "GetNintendoAccountVerificationUrlCache"}, // 9.0.0+
            {134, nullptr, "RefreshNintendoAccountVerificationUrlCache"}, // 9.0.0+
            {135, nullptr, "RefreshNintendoAccountVerificationUrlCacheAsyncIfSecondsElapsed"}, // 9.0.0+
            {136, &IManagerForSystemService::GetNintendoAccountUserResourceCache, "GetNintendoAccountUserResourceCache"}, // 19.0.0+
            {140, nullptr, "GetNetworkServiceLicenseCache"}, // 5.0.0+
            {141, nullptr, "RefreshNetworkServiceLicenseCacheAsync"}, // 5.0.0+
            {142, nullptr, "RefreshNetworkServiceLicenseCacheAsyncIfSecondsElapsed"}, // 5.0.0+
            {143, D<&IManagerForSystemService::GetNetworkServiceLicenseCacheEx>, "GetNetworkServiceLicenseCacheEx"}, // 15.0.0+
            {150, nullptr, "CreateAuthorizationRequest"},
            {160, nullptr, "RequiresUpdateNetworkServiceAccountIdTokenCache"},
            {161, nullptr, "RequireReauthenticationOfNetworkServiceAccount"},
            {170, nullptr, "CreateDeviceHistoryRequest"}, // 17.0.0+
            {180, nullptr, "GetRequestForNintendoAccountReauthentication"} // 18.0.0+
        };
        // clang-format on

        RegisterHandlers(functions);
    }

private:
    Result CheckAvailability() {
        LOG_WARNING(Service_ACC, "(STUBBED) called");
        R_SUCCEED();
    }

    Result GetAccountId(Out<u64> out_account_id) {
        LOG_DEBUG(Service_ACC, "called");
        // [OpenPak] The network-service-account id (BAAS user id) is the player's online
        // identity; NPLN titles send it to the online server, which rejects a local profile hash.
        LOG_INFO(Service_ACC, "[OpenPak] GetAccountId -> {}", EffectiveNsaId(account_id.RawString(),
                                                                             account_id.Hash()));
        *out_account_id = EffectiveNsaId(account_id.RawString(), account_id.Hash());
        R_SUCCEED();
    }

    void EnsureIdTokenCacheAsync(HLERequestContext& ctx) {
        LOG_DEBUG(Service_ACC, "called");

        ensure_token_id->Start();

        IPC::ResponseBuilder rb{ctx, 2, 0, 1};
        rb.Push(ResultSuccess);
        rb.PushIpcInterface(ctx, ensure_token_id);
    }

    void LoadIdTokenCacheDeprecated(HLERequestContext& ctx) {
        LOG_DEBUG(Service_ACC, "called");

        ensure_token_id->LoadIdTokenCache(ctx);
    }

    void LoadIdTokenCache(HLERequestContext& ctx) {
        LOG_DEBUG(Service_ACC, "called");

        const std::vector<u8> token_bytes = IdTokenBytes(account_id.RawString());
        WriteIdTokenCache(ctx, token_bytes);

        IPC::ResponseBuilder rb{ctx, 4};
        rb.Push(ResultSuccess);
        rb.Push<u32>(static_cast<u32>(token_bytes.size()));
        rb.Push(0);
    }

    void GetNintendoAccountId(HLERequestContext& ctx) {
        std::optional<OpenPakAccount::NintendoAccountInfo> account;
        const Result result = NintendoAccountOf(account_id, account);
        LOG_DEBUG(Service_ACC, "called, linked={}", result.IsSuccess());
        if (result.IsError()) {
            PushResult(ctx, result);
            return;
        }
        IPC::ResponseBuilder rb{ctx, 4};
        rb.Push(ResultSuccess);
        rb.Push(account->id);
    }

    // [Harbor] 131: refresh the cached Nintendo Account resource. Older links with no retained
    // OAuth credential report the cache unavailable when the async context completes. 132 needs
    // Harbor's unaligned domain-object offset support; until that IPC change is ported the command
    // keeps Eden's existing nullptr handler (136 itself is synchronous and fully implemented).
    void RefreshUserResourceAsync(HLERequestContext& ctx) {
        IPC::ResponseBuilder rb{ctx, 2, 0, 1};
        rb.Push(ResultSuccess);
        rb.PushIpcInterface<OpenPakAsyncContext>(
            ctx, system, worker,
            [uid = OpenPakAccount::UidString(account_id)](std::stop_token stop,
                                                          std::vector<u8>&) {
                return OpenPakAccount::RefreshUserResource(uid, 0, stop);
            });
    }

    // [Harbor] 136: the Nintendo Account id plus the module's users/me cache as a NasUserBase
    // (0x270 bytes). The type-6 B buffer is the module's own work memory and must be at least
    // 0x800 bytes; C is the NasUserBase. In particular the country at 0x204 is the value a game
    // uses for the player flag.
    void GetNintendoAccountUserResourceCache(HLERequestContext& ctx) {
        const auto& b = ctx.BufferDescriptorB();
        const auto& c = ctx.BufferDescriptorC();
        constexpr std::size_t NasUserBaseSize = NintendoAccountOAuth::NasUserBaseSize;
        if (b.empty() || b[0].Size() < 0x800 || c.empty() || c[0].Size() < NasUserBaseSize) {
            LOG_WARNING(Service_ACC,
                        "acc: GetNintendoAccountUserResourceCache buffers not as expected (map {}, "
                        "pointer {})",
                        b.size(), c.size());
            PushResult(ctx, ResultInvalidBufferSize);
            return;
        }

        std::optional<OpenPakAccount::NintendoAccountInfo> account;
        if (const Result result = NintendoAccountOf(account_id, account); result.IsError()) {
            LOG_DEBUG(Service_ACC, "called, not linked");
            PushResult(ctx, result);
            return;
        }

        // systemWeb splits the birthday at fixed offsets and asserts on a shorter one; without
        // one the honest state is the module's "no users/me cache".
        if (!NintendoAccountOAuth::IsUsableBirthday(account->birthday)) {
            LOG_WARNING(Service_ACC,
                        "acc: the login reply has no usable birthday; Nintendo Account cache "
                        "reported missing");
            PushResult(ctx, ResultNintendoAccountUserResourceCacheNotFound);
            return;
        }

        const auto user =
            NintendoAccountOAuth::NasUserBase(account->nickname, account->birthday, account->country,
                                              account->names);
        ctx.WriteBufferC(user.data(), user.size(), 0);

        // The account's data stays out of the log: it ends up in crash reports.
        LOG_DEBUG(Service_ACC, "called, linked account data written (birthday present, country {} chars)",
                  account->country.size());
        IPC::ResponseBuilder rb{ctx, 4};
        rb.Push(ResultSuccess);
        rb.Push(account->id);
    }

    Result GetNetworkServiceLicenseCacheEx(Out<u32> out_license, Out<s64> out_expiration) {
        LOG_DEBUG(Service_ACC, "called.");

        // [OpenPak] OpenPak entitles every linked account: Subscribed, no Expansion Pack. A title
        // that reads NoSubscription (0) here refuses online play at once.
        LOG_INFO(Service_ACC, "[OpenPak] GetNetworkServiceLicenseCacheEx -> Subscribed");
        *out_license = 1;
        *out_expiration = 0;

        R_SUCCEED();
    }

    std::shared_ptr<EnsureTokenIdCacheAsyncInterface> ensure_token_id{};
    Common::UUID account_id;
    std::shared_ptr<OpenPak::AsyncWorker> worker;
};

// 3.0.0+
class IFloatingRegistrationRequest final : public ServiceFramework<IFloatingRegistrationRequest> {
public:
    explicit IFloatingRegistrationRequest(Core::System& system_, Common::UUID)
        : ServiceFramework{system_, "IFloatingRegistrationRequest"} {
        // clang-format off
        static const FunctionInfo functions[] = {
            {0, nullptr, "GetSessionId"},
            {12, nullptr, "GetAccountId"},
            {13, nullptr, "GetLinkedNintendoAccountId"},
            {14, nullptr, "GetNickname"},
            {15, nullptr, "GetProfileImage"},
            {16, nullptr, "GetProfileLargeImage"}, // 18.0.0+
            {21, nullptr, "LoadIdTokenCache"},
            {100, nullptr, "RegisterUser"}, // [1.0.0-3.0.2] RegisterAsync
            {101, nullptr, "RegisterUserWithUid"}, // [1.0.0-3.0.2] RegisterWithUidAsync
            {102, nullptr, "RegisterNetworkServiceAccountAsync"}, // 4.0.0+
            {103, nullptr, "RegisterNetworkServiceAccountWithUidAsync"}, // 4.0.0+
            {110, nullptr, "SetSystemProgramIdentification"},
            {111, nullptr, "EnsureIdTokenCacheAsync"},
        };
        // clang-format on

        RegisterHandlers(functions);
    }
};

class IAdministrator final : public ServiceFramework<IAdministrator> {
public:
    explicit IAdministrator(Core::System& system_, std::shared_ptr<ProfileManager> profile_manager_,
                            std::shared_ptr<OpenPak::AsyncWorker> worker_, Common::UUID uuid)
        : ServiceFramework{system_, "IAdministrator"}, profile_manager{std::move(profile_manager_)},
          worker{std::move(worker_)}, account_id{uuid} {
        // clang-format off
        static const FunctionInfo functions[] = {
            {0, nullptr, "CheckAvailability"},
            {1, nullptr, "GetAccountId"},
            {2, nullptr, "EnsureIdTokenCacheAsync"},
            {3, nullptr, "LoadIdTokenCache"},
            {100, nullptr, "SetSystemProgramIdentification"},
            {101, nullptr, "RefreshNotificationTokenAsync"}, // 7.0.0+
            {110, nullptr, "GetServiceEntryRequirementCache"}, // 4.0.0+
            {111, nullptr, "InvalidateServiceEntryRequirementCache"}, // 4.0.0+
            {112, nullptr, "InvalidateTokenCache"}, // 4.0.0 - 6.2.0
            {113, nullptr, "GetServiceEntryRequirementCacheForOnlinePlay"}, // 6.1.0+
            {120, nullptr, "GetNintendoAccountId"},
            {121, nullptr, "CalculateNintendoAccountAuthenticationFingerprint"}, // 9.0.0+
            {130, nullptr, "GetNintendoAccountUserResourceCache"},
            {131, nullptr, "RefreshNintendoAccountUserResourceCacheAsync"},
            {132, nullptr, "RefreshNintendoAccountUserResourceCacheAsyncIfSecondsElapsed"},
            {133, nullptr, "GetNintendoAccountVerificationUrlCache"}, // 9.0.0+
            {134, nullptr, "RefreshNintendoAccountVerificationUrlCacheAsync"}, // 9.0.0+
            {135, nullptr, "RefreshNintendoAccountVerificationUrlCacheAsyncIfSecondsElapsed"}, // 9.0.0+
            {140, nullptr, "GetNetworkServiceLicenseCache"}, // 5.0.0+
            {141, nullptr, "RefreshNetworkServiceLicenseCacheAsync"}, // 5.0.0+
            {142, nullptr, "RefreshNetworkServiceLicenseCacheAsyncIfSecondsElapsed"}, // 5.0.0+
            {143, nullptr, "GetNetworkServiceLicenseCacheEx"},
            {150, &IAdministrator::CreateAuthorizationRequest, "CreateAuthorizationRequest"},
            {160, nullptr, "RequiresUpdateNetworkServiceAccountIdTokenCache"},
            {161, nullptr, "RequireReauthenticationOfNetworkServiceAccount"},
            {170, nullptr, "CreateDeviceHistoryRequest"}, // 17.0.0+
            {180, nullptr, "GetRequestForNintendoAccountReauthentication"}, // 18.0.0+
            {200, nullptr, "IsRegistered"},
            {201, nullptr, "RegisterAsync"},
            {202, nullptr, "UnregisterAsync"},
            {203, nullptr, "DeleteRegistrationInfoLocally"},
            {220, nullptr, "SynchronizeProfileAsync"},
            {221, nullptr, "UploadProfileAsync"},
            {222, nullptr, "SynchronizaProfileAsyncIfSecondsElapsed"},
            {250, &IAdministrator::IsLinkedWithNintendoAccount, "IsLinkedWithNintendoAccount"},
            {251, &IAdministrator::CreateProcedureToLinkWithNintendoAccount,
             "CreateProcedureToLinkWithNintendoAccount"},
            {252, &IAdministrator::ResumeProcedureToLinkWithNintendoAccount,
             "ResumeProcedureToLinkWithNintendoAccount"},
            {255, nullptr, "CreateProcedureToUpdateLinkageStateOfNintendoAccount"},
            {256, nullptr, "ResumeProcedureToUpdateLinkageStateOfNintendoAccount"},
            {260, nullptr, "CreateProcedureToLinkNnidWithNintendoAccount"}, // 3.0.0+
            {261, nullptr, "ResumeProcedureToLinkNnidWithNintendoAccount"}, // 3.0.0+
            {280, nullptr, "ProxyProcedureToAcquireApplicationAuthorizationForNintendoAccount"},
            {290, &IAdministrator::GetRequestForNintendoAccountUserResourceView,
             "GetRequestForNintendoAccountUserResourceView"}, // 8.0.0+
            {300, nullptr, "TryRecoverNintendoAccountUserStateAsync"}, // 6.0.0+
            {400, nullptr, "IsServiceEntryRequirementCacheRefreshRequiredForOnlinePlay"}, // 6.1.0+
            {401, nullptr, "RefreshServiceEntryRequirementCacheForOnlinePlayAsync"}, // 6.1.0+
            {900, nullptr, "GetAuthenticationInfoForWin"}, // 9.0.0+
            {901, nullptr, "ImportAsyncForWin"}, // 9.0.0+
            {997, nullptr, "DebugUnlinkNintendoAccountAsync"},
            {998, nullptr, "DebugSetAvailabilityErrorDetail"},
        };
        // clang-format on

        RegisterHandlers(functions);
    }

private:
    void IsLinkedWithNintendoAccount(HLERequestContext& ctx) {
        OpenPakAccount::ApplyPendingAdoptions(*profile_manager);
        const bool linked = OpenPakAccount::IsActiveLinked(account_id);

        // Link state comes from the server at each boot: the active user's first sign-in of this
        // process is started here when nothing has asked for one yet.
        if (!linked && OpenPakAccount::Enabled() &&
            OpenPakAccount::UidString(account_id) == OpenPak::Platform::ProfileId()) {
            OpenPakAccount::EnsureAndAdoptInBackground(OpenPakAccount::UidString(account_id));
        }

        LOG_DEBUG(Service_ACC, "called, linked={}", linked);
        IPC::ResponseBuilder rb{ctx, 3};
        rb.Push(ResultSuccess);
        rb.Push(linked);
    }

    void CreateProcedureToLinkWithNintendoAccount(HLERequestContext& ctx) {
        Linkage(ctx, std::nullopt);
    }

    void ResumeProcedureToLinkWithNintendoAccount(HLERequestContext& ctx) {
        IPC::RequestParser rp{ctx};
        const auto id = rp.PopRaw<ProcedureSessionId>();
        if (id.IsZero()) {
            PushResult(ctx, ResultSfInvalidArgument);
            return;
        }
        Linkage(ctx, id);
    }

    void GetRequestForNintendoAccountUserResourceView(HLERequestContext& ctx) {
        const auto& c = ctx.BufferDescriptorC();
        if (c.empty() || c[0].Size() == 0) {
            PushResult(ctx, ResultInvalidBufferSize);
            return;
        }

        std::string token;
        if (const Result result = OpenPakAccount::LinkedIdToken(account_id, token);
            result.IsError()) {
            LOG_DEBUG(Service_ACC, "called, not linked");
            PushResult(ctx, result);
            return;
        }

        const std::size_t capacity =
            std::min<std::size_t>(c[0].Size(), NintendoAccountOAuth::UserResourceViewUrlSize);
        const auto url = NintendoAccountOAuth::UserResourceViewUrl(token, capacity);
        if (!url) {
            LOG_WARNING(Service_ACC, "acc: the profile page URL does not fit the {}-byte buffer",
                        capacity);
            PushResult(ctx, ResultInvalidBufferSize);
            return;
        }
        std::vector<u8> out(capacity);
        std::memcpy(out.data(), url->data(), url->size());
        ctx.WriteBufferC(out.data(), out.size(), 0);

        LOG_INFO(Service_ACC, "acc: Nintendo Account profile page requested");
        PushResult(ctx, ResultSuccess);
    }

    void CreateAuthorizationRequest(HLERequestContext& ctx);

    void Linkage(HLERequestContext& ctx, std::optional<ProcedureSessionId> resume) {
        if (OpenPakAccount::IsActiveLinked(account_id)) {
            PushResult(ctx, ResultNintendoAccountAlreadyLinked);
            return;
        }
        auto procedure =
            std::make_shared<IOAuthProcedureForNintendoAccountLinkage>(system, worker, account_id);
        if (resume) {
            if (const Result result = procedure->Resume(*resume); result.IsError()) {
                PushResult(ctx, result);
                return;
            }
        }
        LOG_INFO(Service_ACC, "acc: Nintendo Account linkage procedure {}",
                 resume ? "resumed" : "created");
        IPC::ResponseBuilder rb{ctx, 2, 0, 1};
        rb.Push(ResultSuccess);
        rb.PushIpcInterface<IOAuthProcedureForNintendoAccountLinkage>(ctx, std::move(procedure));
    }

    std::shared_ptr<ProfileManager> profile_manager;
    std::shared_ptr<OpenPak::AsyncWorker> worker;
    Common::UUID account_id;
};

// [Harbor] nn::account::nas::IAuthorizationRequest: the title-driven half of the console
// authorization flow. A title that talks to a third-party network (Battle.net for Diablo II:
// Resurrected, EA's Nucleus for Plants vs. Zombies: Battle for Neighborville) asks the account
// system to authorize it against the signed-in user, then collects the proof, an authorization
// code and the id_token, to hand to that network.
//
// The console does this with the silent authorize (prompt=none, response_type "code id_token")
// against accounts.nintendo.com, which nx-baas answers with a redirect whose fragment carries
// state, code and id_token. The request keeps the title's parameters (scope, state, nonce),
// runs that authorize in InvokeWithoutInteractionAsync, and hands the results out: GetState the
// title's own state back, GetAuthorizationCode the code (a 0x200 buffer), GetIdToken the NA
// id_token (0x600). When the authorize cannot be done, both proofs fall back to the user's
// OpenPak id_token, the credential OpenPak's check_token resolves.
class IAuthorizationRequest final : public ServiceFramework<IAuthorizationRequest> {
public:
    /// What the request holds; the async work fills it in while the guest polls.
    struct Held {
        std::mutex mutex;
        std::string scope;
        std::string state;
        std::string nonce;
        std::string code;
        std::string id_token;
    };

    explicit IAuthorizationRequest(Core::System& system_, Common::UUID user_,
                                   std::shared_ptr<OpenPak::AsyncWorker> worker_,
                                   std::vector<u8> parameters)
        : ServiceFramework{system_, "IAuthorizationRequest"}, user{user_},
          worker{std::move(worker_)}, held{std::make_shared<Held>()},
          session_id{std::random_device{}() | (u64{std::random_device{}()} << 32)} {
        // NintendoAccountAuthorizationRequestParameters: scope[0x100] at +0, state[0x80] at
        // +0x100, nonce[0x80] after it; each a NUL-terminated string.
        const auto field = [&parameters](std::size_t offset, std::size_t size) {
            std::string out;
            for (std::size_t i = offset; i < offset + size && i < parameters.size(); ++i) {
                if (parameters[i] == 0) {
                    break;
                }
                out.push_back(static_cast<char>(parameters[i]));
            }
            return out;
        };
        held->scope = field(0, 0x100);
        held->state = field(0x100, 0x80);
        held->nonce = field(0x180, 0x80);
        LOG_INFO(Service_ACC, "acc: authorization request (scope '{}', state {} bytes, nonce {} bytes)",
                 held->scope, held->state.size(), held->nonce.size());
        // clang-format off
        static const FunctionInfo functions[] = {
            {0, &IAuthorizationRequest::GetSessionId, "GetSessionId"},
            {10, &IAuthorizationRequest::InvokeWithoutInteractionAsync, "InvokeWithoutInteractionAsync"},
            {19, &IAuthorizationRequest::IsAuthorized, "IsAuthorized"},
            {20, &IAuthorizationRequest::GetAuthorizationCode, "GetAuthorizationCode"},
            {21, &IAuthorizationRequest::GetIdToken, "GetIdToken"},
            {22, &IAuthorizationRequest::GetState, "GetState"},
        };
        // clang-format on

        RegisterHandlers(functions);
    }

private:
    static std::string UrlEncode(std::string_view in) {
        static constexpr char hex[] = "0123456789ABCDEF";
        std::string out;
        for (const unsigned char c : in) {
            if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
                out.push_back(static_cast<char>(c));
            } else {
                out.push_back('%');
                out.push_back(hex[c >> 4]);
                out.push_back(hex[c & 15]);
            }
        }
        return out;
    }

    static std::string UrlDecode(std::string_view in) {
        std::string out;
        for (std::size_t i = 0; i < in.size(); ++i) {
            if (in[i] == '%' && i + 2 < in.size() && std::isxdigit(static_cast<unsigned char>(in[i + 1])) &&
                std::isxdigit(static_cast<unsigned char>(in[i + 2]))) {
                out.push_back(static_cast<char>(std::stoi(std::string{in.substr(i + 1, 2)}, nullptr, 16)));
                i += 2;
            } else if (in[i] == '+') {
                out.push_back(' ');
            } else {
                out.push_back(in[i]);
            }
        }
        return out;
    }

    /// The silent authorize, as the account module sends it. True when the answer carried a code
    /// and an id_token and echoed the title's state.
    static bool Authorize(const std::string& uid, u64 program_id, Held& held) {
        if (!OpenPak::Session::Enabled() || program_id == 0) {
            return false;
        }
        OpenPak::Session::Ensure(uid);
        const std::string bearer = OpenPak::Session::IdToken(uid);
        if (bearer.empty()) {
            return false;
        }
        const std::string client = std::format("{:016x}", program_id);
        std::string scope, state, nonce;
        {
            std::scoped_lock lock{held.mutex};
            scope = held.scope;
            state = held.state;
            nonce = held.nonce;
        }
        std::string body = "prompt=none&response_type=" + UrlEncode("code id_token") +
                           "&client_id=" + client +
                           "&redirect_uri=" + UrlEncode("npf" + client + "://auth") +
                           "&scope=" + UrlEncode(scope) + "&state=" + UrlEncode(state) +
                           "&nonce=" + UrlEncode(nonce);
        const auto reply = OpenPak::Session::Send(
            "POST", "accounts.nintendo.com", "/connect/1.0.0/authorize",
            {{"Authorization", "Bearer " + bearer}}, "application/x-www-form-urlencoded", body);
        const auto hash = reply.location.find('#');
        if (reply.status / 100 != 3 || hash == std::string::npos) {
            LOG_WARNING(Service_ACC, "acc: silent authorize answered {}", reply.status);
            return false;
        }
        std::string code, id_token, echoed, error;
        std::string_view fragment{reply.location};
        fragment.remove_prefix(hash + 1);
        while (!fragment.empty()) {
            const auto amp = fragment.find('&');
            const std::string_view pair = fragment.substr(0, amp);
            const auto eq = pair.find('=');
            if (eq != std::string_view::npos) {
                const std::string_view key = pair.substr(0, eq);
                const std::string value = UrlDecode(pair.substr(eq + 1));
                if (key == "code") {
                    code = value;
                } else if (key == "id_token") {
                    id_token = value;
                } else if (key == "state") {
                    echoed = value;
                } else if (key == "error") {
                    error = value;
                }
            }
            fragment = amp == std::string_view::npos ? std::string_view{} : fragment.substr(amp + 1);
        }
        if (!error.empty() || code.empty() || id_token.empty()) {
            LOG_WARNING(Service_ACC, "acc: silent authorize refused ({})",
                        error.empty() ? "no code" : error);
            return false;
        }
        std::scoped_lock lock{held.mutex};
        held.code = std::move(code);
        held.id_token = std::move(id_token);
        if (!echoed.empty()) {
            held.state = std::move(echoed);
        }
        return true;
    }

    void GetSessionId(HLERequestContext& ctx) {
        IPC::ResponseBuilder rb{ctx, 4};
        rb.Push(ResultSuccess);
        rb.Push(session_id);
    }

    void InvokeWithoutInteractionAsync(HLERequestContext& ctx) {
        // The title polls the async shape; the work is the silent authorize for the user.
        const u64 program_id = system.GetApplicationProcessProgramID();
        IPC::ResponseBuilder rb{ctx, 2, 0, 1};
        rb.Push(ResultSuccess);
        rb.PushIpcInterface<OpenPakAsyncContext>(
            ctx, system, worker,
            [uid = OpenPakAccount::UidString(user), program_id,
             held = held](std::stop_token, std::vector<u8>&) {
                if (OpenPakAccount::Enabled()) {
                    OpenPak::Session::Ensure(uid);
                    if (Authorize(uid, program_id, *held)) {
                        LOG_INFO(Service_ACC, "acc: authorization request done (code and id_token)");
                    }
                }
                return ResultSuccess;
            });
    }

    void IsAuthorized(HLERequestContext& ctx) {
        IPC::ResponseBuilder rb{ctx, 3};
        rb.Push(ResultSuccess);
        rb.Push<u8>(1);
    }

    /// Writes `value` to the guest's buffer when it has one; the size is always answered, so a
    /// title that only wants the size asks with no buffer.
    void AnswerString(HLERequestContext& ctx, const std::string& value) {
        if (ctx.CanWriteBuffer() && ctx.GetWriteBufferSize() > 0 && !value.empty()) {
            if (value.size() > ctx.GetWriteBufferSize()) {
                LOG_WARNING(Service_ACC, "acc: answer is {} bytes, guest buffer is {}",
                            value.size(), ctx.GetWriteBufferSize());
                PushResult(ctx, ResultInvalidBufferSize);
                return;
            }
            ctx.WriteBuffer(value.data(), value.size());
        }
        IPC::ResponseBuilder rb{ctx, 3};
        rb.Push(ResultSuccess);
        rb.Push<u32>(static_cast<u32>(value.size()));
    }

    std::string Fallback() const {
        return OpenPakAccount::Enabled()
                   ? OpenPak::Session::IdToken(OpenPakAccount::UidString(user))
                   : std::string{};
    }

    void GetAuthorizationCode(HLERequestContext& ctx) {
        std::string code;
        {
            std::scoped_lock lock{held->mutex};
            code = held->code;
        }
        AnswerString(ctx, code.empty() ? Fallback() : code);
    }

    void GetIdToken(HLERequestContext& ctx) {
        std::string token;
        {
            std::scoped_lock lock{held->mutex};
            token = held->id_token;
        }
        AnswerString(ctx, token.empty() ? Fallback() : token);
    }

    void GetState(HLERequestContext& ctx) {
        std::string state;
        {
            std::scoped_lock lock{held->mutex};
            state = held->state;
        }
        AnswerString(ctx, state);
    }

    Common::UUID user;
    std::shared_ptr<OpenPak::AsyncWorker> worker;
    std::shared_ptr<Held> held;
    u64 session_id;
};

void IAdministrator::CreateAuthorizationRequest(HLERequestContext& ctx) {
    LOG_DEBUG(Service_ACC, "called");
    std::vector<u8> parameters;
    if (ctx.CanReadBuffer()) {
        parameters = ctx.ReadBufferCopy();
    }
    IPC::ResponseBuilder rb{ctx, 2, 0, 1};
    rb.Push(ResultSuccess);
    rb.PushIpcInterface<IAuthorizationRequest>(ctx, system, account_id, worker,
                                               std::move(parameters));
}

class IOAuthProcedure final : public ServiceFramework<IOAuthProcedure> {
public:
    explicit IOAuthProcedure(Core::System& system_, Common::UUID)
        : ServiceFramework{system_, "IOAuthProcedure"} {
        // clang-format off
        static const FunctionInfo functions[] = {
            {0, nullptr, "PrepareAsync"},
            {1, nullptr, "GetRequest"},
            {2, nullptr, "ApplyResponse"},
            {3, nullptr, "ApplyResponseAsync"},
            {10, nullptr, "Suspend"},
        };
        // clang-format on

        RegisterHandlers(functions);
    }
};

// 3.0.0+
class IOAuthProcedureForExternalNsa final : public ServiceFramework<IOAuthProcedureForExternalNsa> {
public:
    explicit IOAuthProcedureForExternalNsa(Core::System& system_, Common::UUID)
        : ServiceFramework{system_, "IOAuthProcedureForExternalNsa"} {
        // clang-format off
        static const FunctionInfo functions[] = {
            {0, nullptr, "PrepareAsync"},
            {1, nullptr, "GetRequest"},
            {2, nullptr, "ApplyResponse"},
            {3, nullptr, "ApplyResponseAsync"},
            {10, nullptr, "Suspend"},
            {100, nullptr, "GetAccountId"},
            {101, nullptr, "GetLinkedNintendoAccountId"},
            {102, nullptr, "GetNickname"},
            {103, nullptr, "GetProfileImage"},
            {104, nullptr, "GetProfileLargeImage"} // 18.0.0+
        };
        // clang-format on

        RegisterHandlers(functions);
    }
};

class INotifier final : public ServiceFramework<INotifier> {
public:
    explicit INotifier(Core::System& system_, Common::UUID,
                       std::shared_ptr<ProfileManager> state_change_profiles_ = nullptr)
        : ServiceFramework{system_, "INotifier"}, service_context{system_, "INotifier"},
          state_change_profiles{std::move(state_change_profiles_)} {
        // clang-format off
        static const FunctionInfo functions[] = {
            {0, &INotifier::GetSystemEvent, "GetSystemEvent"},
        };
        // clang-format on

        RegisterHandlers(functions);
        event = service_context.CreateEvent("INotifier:Event");
        if (state_change_profiles) {
            state_change_token = state_change_profiles->RegisterUserStateChangeCallback([this] {
                if (event != nullptr && system.IsPoweredOn()) {
                    event->Signal(system.Kernel());
                }
            });
            // Direct-boot sessions open the active profile before the firmware's friends module
            // obtains this notifier; signal once so it picks up the running application right away.
            if (state_change_profiles->GetOpenUserCount() > 0) {
                event->Signal(system.Kernel());
            }
        }
    }

    ~INotifier() override {
        if (state_change_profiles && state_change_token != 0) {
            state_change_profiles->UnregisterUserStateChangeCallback(state_change_token);
        }
        service_context.CloseEvent(event);
    }

private:
    void GetSystemEvent(HLERequestContext& ctx) {
        IPC::ResponseBuilder rb{ctx, 2, 1};
        rb.Push(ResultSuccess);
        rb.PushCopyObjects(ctx, event->GetReadableEvent());
    }

    KernelHelpers::ServiceContext service_context;
    Kernel::KEvent* event{};
    std::shared_ptr<ProfileManager> state_change_profiles;
    u64 state_change_token{};
};

// [OpenPak] Ported from Harbor (63957345e9): firmware friends waits on this notifier (GetSystemEvent)
// and re-reads the open users when it signals; wiring it to ProfileManager's open-user changes lets
// real-firmware friend presence track the running application (Splatoon 2/3 private battles).
void Module::Interface::GetUserStateChangeNotifier(HLERequestContext& ctx) {
    LOG_DEBUG(Service_ACC, "called");
    IPC::ResponseBuilder rb{ctx, 2, 0, 1};
    rb.Push(ResultSuccess);
    rb.PushIpcInterface<INotifier>(ctx, system, Common::UUID{}, profile_manager);
}

class IProfileCommon : public ServiceFramework<IProfileCommon> {
public:
    explicit IProfileCommon(Core::System& system_, const char* name, bool editor_commands,
                            Common::UUID user_id_, ProfileManager& profile_manager_)
        : ServiceFramework{system_, name}, profile_manager{profile_manager_}, user_id{user_id_} {
        // clang-format off
        static const FunctionInfo functions[] = {
            {0, &IProfileCommon::Get, "Get"},
            {1, &IProfileCommon::GetBase, "GetBase"},
            {10, &IProfileCommon::GetImageSize, "GetImageSize"},
            {11, &IProfileCommon::LoadImage, "LoadImage"},
            {20, &IProfileCommon::Unknown20, "Unknown20"},
            {21, &IProfileCommon::Unknown21, "Unknown21"},
            {30, &IProfileCommon::Unknown30, "Unknown30"}
        };
        // clang-format on
        RegisterHandlers(functions);

        if (editor_commands) {
            // clang-format off
            static const FunctionInfo editor_functions[] = {
                {100, &IProfileCommon::Store, "Store"},
                {101, &IProfileCommon::StoreWithImage, "StoreWithImage"},
                {110, &IProfileCommon::Unknown110, "Unknown110"}
            };
            // clang-format on

            RegisterHandlers(editor_functions);
        }
    }

protected:
    void Unknown20(HLERequestContext& ctx) {
        LOG_DEBUG(Service_ACC, "(STUBBED) called.");

        // TODO (jarrodnorwell)
        // inbytes: 0x0, outbytes: 0x4

        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    void Unknown21(HLERequestContext& ctx) {
        LOG_DEBUG(Service_ACC, "(STUBBED) called.");

        // TODO (jarrodnorwell)
        // buffers: [0x6], inbytes: 0x0, outbytes: 0x4

        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    void Unknown30(HLERequestContext& ctx) {
        LOG_DEBUG(Service_ACC, "(STUBBED) called.");

        // TODO (jarrodnorwell)
        // inbytes: 0x0, outbytes: 0x10

        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    void Unknown110(HLERequestContext& ctx) {
        LOG_DEBUG(Service_ACC, "(STUBBED) called.");

        // TODO (jarrodnorwell)
        // buffer_entry_sizes: [0x80, 0x0], buffers: [0x19, 0x5], inbytes: 0x38, outbytes: 0x0

        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    void Get(HLERequestContext& ctx) {
        LOG_DEBUG(Service_ACC, "called user_id=0x{}", user_id.RawString());
        ProfileBase profile_base{};
        UserData data{};
        if (profile_manager.GetProfileBaseAndData(user_id, profile_base, data)) {
            ctx.WriteBuffer(data);
            IPC::ResponseBuilder rb{ctx, 16};
            rb.Push(ResultSuccess);
            rb.PushRaw(profile_base);
        } else {
            LOG_ERROR(Service_ACC, "Failed to get profile base and data for user=0x{}",
                      user_id.RawString());
            IPC::ResponseBuilder rb{ctx, 2};
            rb.Push(ResultUnknown); // TODO(ogniK): Get actual error code
        }
    }

    void GetBase(HLERequestContext& ctx) {
        LOG_DEBUG(Service_ACC, "called user_id=0x{}", user_id.RawString());
        ProfileBase profile_base{};
        if (profile_manager.GetProfileBase(user_id, profile_base)) {
            IPC::ResponseBuilder rb{ctx, 16};
            rb.Push(ResultSuccess);
            rb.PushRaw(profile_base);
        } else {
            LOG_ERROR(Service_ACC, "Failed to get profile base for user=0x{}", user_id.RawString());
            IPC::ResponseBuilder rb{ctx, 2};
            rb.Push(ResultUnknown); // TODO(ogniK): Get actual error code
        }
    }

    void LoadImage(HLERequestContext& ctx) {
        LOG_DEBUG(Service_ACC, "called");

        IPC::ResponseBuilder rb{ctx, 3};
        rb.Push(ResultSuccess);

        const Common::FS::IOFile image(GetImagePath(user_id), Common::FS::FileAccessMode::Read,
                                       Common::FS::FileType::BinaryFile);
        if (!image.IsOpen()) {
            LOG_WARNING(Service_ACC,
                        "Failed to load user provided image! Falling back to built-in backup...");
            ctx.WriteBuffer(Core::Constants::ACCOUNT_BACKUP_JPEG);
            rb.Push(static_cast<u32>(Core::Constants::ACCOUNT_BACKUP_JPEG.size()));
            return;
        }

        std::vector<u8> buffer(image.GetSize());

        if (image.Read(buffer) != buffer.size()) {
            LOG_ERROR(Service_ACC, "Failed to read all the bytes in the user provided image.");
        }

        SanitizeJPEGImageSize(buffer);

        ctx.WriteBuffer(buffer);
        rb.Push(static_cast<u32>(buffer.size()));
    }

    void GetImageSize(HLERequestContext& ctx) {
        LOG_DEBUG(Service_ACC, "called");
        IPC::ResponseBuilder rb{ctx, 3};
        rb.Push(ResultSuccess);

        const Common::FS::IOFile image(GetImagePath(user_id), Common::FS::FileAccessMode::Read,
                                       Common::FS::FileType::BinaryFile);

        if (!image.IsOpen()) {
            LOG_WARNING(Service_ACC,
                        "Failed to load user provided image! Falling back to built-in backup...");
            rb.Push(static_cast<u32>(Core::Constants::ACCOUNT_BACKUP_JPEG.size()));
            return;
        }

        std::vector<u8> buffer(image.GetSize());

        if (image.Read(buffer) != buffer.size()) {
            LOG_ERROR(Service_ACC, "Failed to read all the bytes in the user provided image.");
        }

        SanitizeJPEGImageSize(buffer);
        rb.Push(static_cast<u32>(buffer.size()));
    }

    void LoadIdTokenCache(HLERequestContext& ctx) {
        LOG_WARNING(Service_ACC, "(STUBBED) called");

        std::vector<u8> token_data(0x100);
        std::fill(token_data.begin(), token_data.end(), u8(0));

        (void)ctx.WriteBuffer(token_data);

        IPC::ResponseBuilder rb{ctx, 3};
        rb.Push(ResultSuccess);
        rb.Push(static_cast<u32>(token_data.size()));
    }

    void GetNintendoAccountUserResourceCacheForApplication(HLERequestContext& ctx) {
        LOG_WARNING(Service_ACC, "(STUBBED) called");

        std::vector<u8> nas_user_base_for_application(0x68);
        (void)ctx.WriteBuffer(nas_user_base_for_application);

        if (ctx.CanWriteBuffer(1)) {
            std::vector<u8> unknown_out_buffer(ctx.GetWriteBufferSize(1));
            (void)ctx.WriteBuffer(unknown_out_buffer, 1);
        }

        IPC::ResponseBuilder rb{ctx, 4};
        rb.Push(ResultSuccess);
        rb.PushRaw<u64>(profile_manager.GetLastOpenedUser().Hash());
    }

    void Store(HLERequestContext& ctx) {
        IPC::RequestParser rp{ctx};
        const auto base = rp.PopRaw<ProfileBase>();

        const auto user_data = ctx.ReadBuffer();

        LOG_DEBUG(Service_ACC, "called, username='{}', timestamp={:016X}, uuid=0x{}",
                  Common::StringFromFixedZeroTerminatedBuffer(
                      reinterpret_cast<const char*>(base.username.data()), base.username.size()),
                  base.timestamp, base.user_uuid.RawString());

        if (user_data.size() < sizeof(UserData)) {
            LOG_ERROR(Service_ACC, "UserData buffer too small!");
            IPC::ResponseBuilder rb{ctx, 2};
            rb.Push(Account::ResultInvalidArrayLength);
            return;
        }

        UserData data;
        std::memcpy(&data, user_data.data(), sizeof(UserData));

        if (!profile_manager.SetProfileBaseAndData(user_id, base, data)) {
            LOG_ERROR(Service_ACC, "Failed to update user data and base!");
            IPC::ResponseBuilder rb{ctx, 2};
            rb.Push(Account::ResultAccountUpdateFailed);
            return;
        }

        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    void StoreWithImage(HLERequestContext& ctx) {
        IPC::RequestParser rp{ctx};
        const auto base = rp.PopRaw<ProfileBase>();

        const auto image_data = ctx.ReadBufferA(0);
        const auto user_data = ctx.ReadBufferX(0);

        LOG_INFO(Service_ACC, "called, username='{}', timestamp={:016X}, uuid=0x{}",
                 Common::StringFromFixedZeroTerminatedBuffer(
                     reinterpret_cast<const char*>(base.username.data()), base.username.size()),
                 base.timestamp, base.user_uuid.RawString());

        if (user_data.size() < sizeof(UserData)) {
            LOG_ERROR(Service_ACC, "UserData buffer too small!");
            IPC::ResponseBuilder rb{ctx, 2};
            rb.Push(Account::ResultInvalidArrayLength);
            return;
        }

        UserData data;
        std::memcpy(&data, user_data.data(), sizeof(UserData));

        Common::FS::IOFile image(GetImagePath(user_id), Common::FS::FileAccessMode::Write,
                                 Common::FS::FileType::BinaryFile);

        if (!image.IsOpen() || !image.SetSize(image_data.size()) ||
            image.Write(image_data) != image_data.size() ||
            !profile_manager.SetProfileBaseAndData(user_id, base, data)) {
            LOG_ERROR(Service_ACC, "Failed to update profile data, base, and image!");
            IPC::ResponseBuilder rb{ctx, 2};
            rb.Push(Account::ResultAccountUpdateFailed);
            return;
        }

        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    ProfileManager& profile_manager;
    Common::UUID user_id{}; ///< The user id this profile refers to.
};

class IProfile final : public IProfileCommon {
public:
    explicit IProfile(Core::System& system_, Common::UUID user_id_,
                      ProfileManager& profile_manager_)
        : IProfileCommon{system_, "IProfile", false, user_id_, profile_manager_} {}
};

class IProfileEditor final : public IProfileCommon {
public:
    explicit IProfileEditor(Core::System& system_, Common::UUID user_id_,
                            ProfileManager& profile_manager_)
        : IProfileCommon{system_, "IProfileEditor", true, user_id_, profile_manager_} {}
};

class ISessionObject final : public ServiceFramework<ISessionObject> {
public:
    explicit ISessionObject(Core::System& system_, Common::UUID)
        : ServiceFramework{system_, "ISessionObject"} {
        // clang-format off
        static const FunctionInfo functions[] = {
            {999, nullptr, "Dummy"},
        };
        // clang-format on

        RegisterHandlers(functions);
    }
};

class IGuestLoginRequest final : public ServiceFramework<IGuestLoginRequest> {
public:
    explicit IGuestLoginRequest(Core::System& system_, Common::UUID)
        : ServiceFramework{system_, "IGuestLoginRequest"} {
        // clang-format off
        static const FunctionInfo functions[] = {
            {0, nullptr, "GetSessionId"},
            {11, nullptr, "Unknown"}, // 1.0.0 - 2.3.0 (the name is blank on Switchbrew)
            {12, nullptr, "GetAccountId"},
            {13, nullptr, "GetLinkedNintendoAccountId"},
            {14, nullptr, "GetNickname"},
            {15, nullptr, "GetProfileImage"},
            {16, nullptr, "GetProfileLargeImage"}, // 18.0.0+
            {21, nullptr, "LoadIdTokenCache"}, // 3.0.0+
        };
        // clang-format on

        RegisterHandlers(functions);
    }
};

class IManagerForApplication final : public ServiceFramework<IManagerForApplication> {
public:
    explicit IManagerForApplication(Core::System& system_,
                                    const std::shared_ptr<ProfileManager>& profile_manager_)
        : ServiceFramework{system_, "IManagerForApplication"},
          ensure_token_id{std::make_shared<EnsureTokenIdCacheAsyncInterface>(
              system, profile_manager_->GetLastOpenedUser().RawString())},
          profile_manager{profile_manager_} {
        // clang-format off
        static const FunctionInfo functions[] = {
            {0, &IManagerForApplication::CheckAvailability, "CheckAvailability"},
            {1, &IManagerForApplication::GetAccountId, "GetAccountId"},
            {2, &IManagerForApplication::EnsureIdTokenCacheAsync, "EnsureIdTokenCacheAsync"},
            {3, &IManagerForApplication::LoadIdTokenCacheDeprecated, "LoadIdTokenCacheDeprecated"},
            {4, &IManagerForApplication::LoadIdTokenCache, "LoadIdTokenCache"},
            {130, &IManagerForApplication::GetNintendoAccountUserResourceCacheForApplication, "GetNintendoAccountUserResourceCacheForApplication"},
            {136, &IManagerForApplication::GetNintendoAccountUserResourceCacheForApplication, "GetNintendoAccountUserResourceCache"}, // 19.0.0+
            {150, nullptr, "CreateAuthorizationRequest"},
            {160, &IManagerForApplication::StoreOpenContext, "StoreOpenContext"},
            {170, &IManagerForApplication::LoadNetworkServiceLicenseKindAsync, "LoadNetworkServiceLicenseKindAsync"},
        };
        // clang-format on

        RegisterHandlers(functions);
    }

private:
    void CheckAvailability(HLERequestContext& ctx) {
        LOG_DEBUG(Service_ACC, "(STUBBED) called");
        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    void GetAccountId(HLERequestContext& ctx) {
        LOG_DEBUG(Service_ACC, "called");

        const auto uuid = profile_manager->GetLastOpenedUser();
        IPC::ResponseBuilder rb{ctx, 4};
        rb.Push(ResultSuccess);
        // [OpenPak] The network-service-account id, not the local profile hash: the online
        // server identities the player by it and refuses a hash that is not the signed-in account.
        const u64 nsa_id = EffectiveNsaId(uuid.RawString(), uuid.Hash());
        LOG_INFO(Service_ACC, "[OpenPak] GetAccountId -> {}", nsa_id);
        rb.PushRaw<u64>(nsa_id);
    }

    void EnsureIdTokenCacheAsync(HLERequestContext& ctx) {
        LOG_DEBUG(Service_ACC, "called");

        ensure_token_id->Start();

        IPC::ResponseBuilder rb{ctx, 2, 0, 1};
        rb.Push(ResultSuccess);
        rb.PushIpcInterface(ctx, ensure_token_id);
    }

    void LoadIdTokenCacheDeprecated(HLERequestContext& ctx) {
        LOG_DEBUG(Service_ACC, "called");

        ensure_token_id->LoadIdTokenCache(ctx);
    }

    void LoadIdTokenCache(HLERequestContext& ctx) {
        LOG_DEBUG(Service_ACC, "called");

        const std::vector<u8> token_bytes =
            IdTokenBytes(profile_manager->GetLastOpenedUser().RawString());
        WriteIdTokenCache(ctx, token_bytes);

        IPC::ResponseBuilder rb{ctx, 4};
        rb.Push(ResultSuccess);
        rb.Push<u32>(static_cast<u32>(token_bytes.size()));
        rb.Push(0);
    }

    void GetNintendoAccountUserResourceCacheForApplication(HLERequestContext& ctx) {
        const auto uuid = profile_manager->GetLastOpenedUser();
        const std::string uid = uuid.RawString();

        // [Harbor] 130/136: (u64 Nintendo Account id, NasUserBaseForApplication 0x68, work buffer
        // >= 0x800). The account module copies birthday, gender, language, country, region and
        // timezone out of this cache; the country at 0x20 is what MK8D and SMM2 send as the
        // player's flag. This is the real module contract, rather than a title-specific patch.
        //
        // The 0x68 out is an auto-select (0x1A) buffer, but MK8D sends it as a pointer (C) buffer.
        // That leaves the work buffer as the only mapped (B) buffer. Auto-select'd, it comes
        // first. Keep both layouts explicit: the old direct WriteBuffer() wrote the 0x68 bytes to
        // the wrong place for the pointer-C form, so the guest read an all-zero country.
        const bool pointer_out =
            !ctx.BufferDescriptorC().empty() && ctx.BufferDescriptorC()[0].Size() != 0;
        const std::size_t work_index = pointer_out ? 0 : 1;
        const std::size_t work_size = ctx.BufferDescriptorB().size() > work_index
                                          ? ctx.BufferDescriptorB()[work_index].Size()
                                          : 0;
        if (work_size < 0x800) {
            PushResult(ctx, ResultInvalidBufferSize);
            return;
        }

        std::optional<OpenPakAccount::NintendoAccountInfo> account;
        if (const Result result = NintendoAccountOf(uuid, account); result.IsError()) {
            LOG_DEBUG(Service_ACC, "called, not linked");
            PushResult(ctx, result);
            return;
        }

        const auto for_application = NintendoAccountOAuth::NasUserBaseForApplication(
            account->birthday, account->country, account->names);
        if (pointer_out) {
            ctx.WriteBufferC(for_application.data(), for_application.size());
        } else {
            ctx.WriteBufferB(for_application.data(), for_application.size());
        }
        std::vector<u8> work(work_size);
        const auto base = NintendoAccountOAuth::NasUserBase(account->nickname, account->birthday,
                                                            account->country, account->names);
        std::memcpy(work.data(), base.data(), base.size());
        ctx.WriteBufferB(work.data(), work.size(), work_index);

        IPC::ResponseBuilder rb{ctx, 4};
        rb.Push(ResultSuccess);
        rb.Push(account->id);
    }

    void StoreOpenContext(HLERequestContext& ctx) {
        LOG_DEBUG(Service_ACC, "called");

        profile_manager->StoreOpenedUsers();

        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    void LoadNetworkServiceLicenseKindAsync(HLERequestContext& ctx);

    std::shared_ptr<EnsureTokenIdCacheAsyncInterface> ensure_token_id{};
    std::shared_ptr<ProfileManager> profile_manager;
};

// 6.0.0+
class IAsyncNetworkServiceLicenseKindContext final
    : public ServiceFramework<IAsyncNetworkServiceLicenseKindContext> {
public:
    explicit IAsyncNetworkServiceLicenseKindContext(Core::System& system_, Common::UUID)
        : ServiceFramework{system_, "IAsyncNetworkServiceLicenseKindContext"},
          service_context{system_, "IAsyncNetworkServiceLicenseKindContext"} {
        // clang-format off
        static const FunctionInfo functions[] = {
            {0, &IAsyncNetworkServiceLicenseKindContext::GetSystemEvent, "GetSystemEvent"},
            {1, &IAsyncNetworkServiceLicenseKindContext::Cancel, "Cancel"},
            {2, &IAsyncNetworkServiceLicenseKindContext::HasDone, "HasDone"},
            {3, &IAsyncNetworkServiceLicenseKindContext::GetResult, "GetResult"},
            {4, &IAsyncNetworkServiceLicenseKindContext::GetNetworkServiceLicenseKind, "GetNetworkServiceLicenseKind"},
            {100, &IAsyncNetworkServiceLicenseKindContext::GetNetworkServiceLicenseKind, "GetNetworkServiceLicenseKind"},
        };
        // clang-format on

        RegisterHandlers(functions);

        completion_event =
            service_context.CreateEvent("IAsyncNetworkServiceLicenseKindContext:CompletionEvent");
        completion_event->Signal(system.Kernel());
    }

    ~IAsyncNetworkServiceLicenseKindContext() override {
        service_context.CloseEvent(completion_event);
    }

private:
    void GetSystemEvent(HLERequestContext& ctx) {
        LOG_DEBUG(Service_ACC, "called");
        IPC::ResponseBuilder rb{ctx, 2, 1};
        rb.Push(ResultSuccess);
        rb.PushCopyObjects(ctx, completion_event->GetReadableEvent());
    }

    void Cancel(HLERequestContext& ctx) {
        LOG_DEBUG(Service_ACC, "called");
        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    void HasDone(HLERequestContext& ctx) {
        LOG_DEBUG(Service_ACC, "called");
        IPC::ResponseBuilder rb{ctx, 3};
        rb.Push(ResultSuccess);
        rb.Push(true);
    }

    void GetResult(HLERequestContext& ctx) {
        LOG_DEBUG(Service_ACC, "called");
        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    void GetNetworkServiceLicenseKind(HLERequestContext& ctx) {
        // nn::account::NetworkServiceLicenseKind: 0 = NoSubscription, 1 = Subscribed.
        LOG_INFO(Service_ACC, "[Nextendo] GetNetworkServiceLicenseKind -> Subscribed");
        IPC::ResponseBuilder rb{ctx, 3};
        rb.Push(ResultSuccess);
        rb.Push<u32>(1);
    }

    KernelHelpers::ServiceContext service_context;
    Kernel::KEvent* completion_event = nullptr;
};

void IManagerForApplication::LoadNetworkServiceLicenseKindAsync(HLERequestContext& ctx) {
    LOG_INFO(Service_ACC, "[Nextendo] LoadNetworkServiceLicenseKindAsync called");

    auto async_context = std::make_shared<IAsyncNetworkServiceLicenseKindContext>(
        system, profile_manager->GetLastOpenedUser());

    IPC::ResponseBuilder rb{ctx, 2, 0, 1};
    rb.Push(ResultSuccess);
    rb.PushIpcInterface(ctx, async_context);
}

class DAUTH_O final : public ServiceFramework<DAUTH_O> {
public:
    explicit DAUTH_O(Core::System& system_, Common::UUID) : ServiceFramework{system_, "dauth:o"} {
        // clang-format off
        static const FunctionInfo functions[] = {
            {0, nullptr, "EnsureAuthenticationTokenCacheAsync"},
            {1, nullptr, "LoadAuthenticationTokenCache"},
            {2, nullptr, "InvalidateAuthenticationTokenCache"},
            {3, nullptr, "IsDeviceAuthenticationTokenCacheAvailable"},
            {10, nullptr, "EnsureEdgeTokenCacheAsync"},
            {11, nullptr, "LoadEdgeTokenCache"},
            {12, nullptr, "InvalidateEdgeTokenCache"},
            {13, nullptr, "IsEdgeTokenCacheAvailable"},
            {20, nullptr, "EnsureApplicationAuthenticationCacheAsync"},
            {21, nullptr, "LoadApplicationAuthenticationTokenCache"},
            {22, nullptr, "LoadApplicationNetworkServiceClientConfigCache"},
            {23, nullptr, "IsApplicationAuthenticationCacheAvailable"},
            {24, nullptr, "InvalidateApplicationAuthenticationCache"},
        };
        // clang-format on

        RegisterHandlers(functions);
    }
};

// 6.0.0+
class IAsyncResult final : public ServiceFramework<IAsyncResult> {
public:
    explicit IAsyncResult(Core::System& system_, Common::UUID)
        : ServiceFramework{system_, "IAsyncResult"} {
        // clang-format off
        static const FunctionInfo functions[] = {
            {0, nullptr, "GetResult"},
            {1, nullptr, "Cancel"},
            {2, nullptr, "IsAvailable"},
            {3, nullptr, "GetSystemEvent"},
        };
        // clang-format on

        RegisterHandlers(functions);
    }
};

void Module::Interface::GetUserCount(HLERequestContext& ctx) {
    LOG_DEBUG(Service_ACC, "called");
    IPC::ResponseBuilder rb{ctx, 3};
    rb.Push(ResultSuccess);
    rb.Push<u32>(static_cast<u32>(profile_manager->GetUserCount()));
}

void Module::Interface::GetUserExistence(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    Common::UUID user_id = rp.PopRaw<Common::UUID>();
    LOG_DEBUG(Service_ACC, "called user_id=0x{}", user_id.RawString());

    IPC::ResponseBuilder rb{ctx, 3};
    rb.Push(ResultSuccess);
    rb.Push(profile_manager->UserExists(user_id));
}

void Module::Interface::ListAllUsers(HLERequestContext& ctx) {
    LOG_DEBUG(Service_ACC, "called");
    ctx.WriteBuffer(profile_manager->GetAllUsers());
    IPC::ResponseBuilder rb{ctx, 2};
    rb.Push(ResultSuccess);
}

void Module::Interface::ListOpenUsers(HLERequestContext& ctx) {
    LOG_DEBUG(Service_ACC, "called");
    ctx.WriteBuffer(profile_manager->GetOpenUsers());
    IPC::ResponseBuilder rb{ctx, 2};
    rb.Push(ResultSuccess);
}

void Module::Interface::GetLastOpenedUser(HLERequestContext& ctx) {
    LOG_DEBUG(Service_ACC, "called");
    IPC::ResponseBuilder rb{ctx, 6};
    rb.Push(ResultSuccess);
    rb.PushRaw<Common::UUID>(profile_manager->GetLastOpenedUser());
}

void Module::Interface::GetProfile(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    Common::UUID user_id = rp.PopRaw<Common::UUID>();
    LOG_DEBUG(Service_ACC, "called user_id=0x{}", user_id.RawString());

    IPC::ResponseBuilder rb{ctx, 2, 0, 1};
    rb.Push(ResultSuccess);
    rb.PushIpcInterface<IProfile>(ctx, system, user_id, *profile_manager);
}

void Module::Interface::IsUserRegistrationRequestPermitted(HLERequestContext& ctx) {
    LOG_WARNING(Service_ACC, "(STUBBED) called");
    IPC::ResponseBuilder rb{ctx, 3};
    rb.Push(ResultSuccess);
    rb.Push(profile_manager->CanSystemRegisterUser());
}

void Module::Interface::InitializeApplicationInfo(HLERequestContext& ctx) {
    LOG_DEBUG(Service_ACC, "called");
    IPC::ResponseBuilder rb{ctx, 2};
    rb.Push(InitializeApplicationInfoBase());
}

void Module::Interface::InitializeApplicationInfoRestricted(HLERequestContext& ctx) {
    LOG_WARNING(Service_ACC, "(Partial implementation) called");

    // TODO(ogniK): We require checking if the user actually owns the title and what not. As of
    // currently, we assume the user owns the title. InitializeApplicationInfoBase SHOULD be called
    // first then we do extra checks if the game is a digital copy.

    IPC::ResponseBuilder rb{ctx, 2};
    rb.Push(InitializeApplicationInfoBase());
}

Result Module::Interface::InitializeApplicationInfoBase() {
    replace_open_users = true;

    if (application_info) {
        LOG_ERROR(Service_ACC, "Application already initialized");
        return Account::ResultApplicationInfoAlreadyInitialized;
    }

    // TODO(ogniK): This should be changed to reflect the target process for when we have multiple
    // processes emulated. As we don't actually have pid support we should assume we're just using
    // our own process
    Glue::ApplicationLaunchProperty launch_property{};
    const auto result = system.GetARPManager().GetLaunchProperty(
        &launch_property, system.GetApplicationProcessProgramID());

    if (result != ResultSuccess) {
        LOG_ERROR(Service_ACC, "Failed to get launch property");
        return Account::ResultInvalidApplication;
    }

    switch (launch_property.base_game_storage_id) {
    case FileSys::StorageId::GameCard:
        application_info.application_type = ApplicationType::GameCard;
        break;
    case FileSys::StorageId::Host:
    case FileSys::StorageId::NandSystem:
    case FileSys::StorageId::NandUser:
    case FileSys::StorageId::SdCard:
    case FileSys::StorageId::None: // Yuzu specific, differs from hardware
        application_info.application_type = ApplicationType::Digital;
        break;
    default:
        LOG_ERROR(Service_ACC, "Invalid game storage ID! storage_id={}",
                  launch_property.base_game_storage_id);
        return Account::ResultInvalidApplication;
    }

    LOG_WARNING(Service_ACC, "ApplicationInfo init required");
    // TODO(ogniK): Actual initialization here

    return ResultSuccess;
}

void Module::Interface::GetBaasAccountManagerForApplication(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    const auto user_id = rp.PopRaw<Common::UUID>();
    LOG_DEBUG(Service_ACC, "called, user_id={}", user_id.FormattedString());

    if (profile_manager->UserExists(user_id)) {
        if (replace_open_users) {
            for (const auto& open_user : profile_manager->GetOpenUsers()) {
                if (open_user.IsValid() && open_user != user_id) {
                    profile_manager->CloseUser(open_user);
                }
            }
            replace_open_users = false;
        }
        profile_manager->OpenUser(user_id);
    }

    // OpenPak: bind the online sign-in to the running title (aauth). aauth's application_version
    // is the installed title version (the applied update's, else the base's) as %08x, as a console
    // sends it; OpenPak's latest-version gate compares it. Using the launch property's version
    // here reports the base version and gets refused (0111 "software update required").
    const u64 program_id = system.GetApplicationProcessProgramID();
    if (program_id != 0) {
        u32 version = FileSys::PatchManager{program_id, system.GetFileSystemController(),
                                            system.GetContentProvider()}
                          .GetGameVersion()
                          .value_or(0);
        if (version == 0) {
            // A title loaded from a file (not installed in NAND/SD) has no version in the
            // registered cache; parse its Meta NCA's CNMT instead (the applied update's first).
            const auto& provider = system.GetContentProvider();
            for (const u64 candidate : {FileSys::GetUpdateTitleID(program_id), program_id}) {
                const auto meta = provider.GetEntry(candidate, FileSys::ContentRecordType::Meta);
                if (!meta || meta->GetSubdirectories().empty()) {
                    LOG_WARNING(Service_ACC, "[OpenPak] no Meta NCA for {:016x}", candidate);
                    continue;
                }
                for (const auto& file : meta->GetSubdirectories()[0]->GetFiles()) {
                    if (file->GetExtension() == "cnmt") {
                        const FileSys::CNMT cnmt(file);
                        version = cnmt.GetTitleVersion();
                        LOG_WARNING(Service_ACC,
                                    "[OpenPak] CNMT candidate={:016x} cnmt_tid={:016x} version={:08x}",
                                    candidate, cnmt.GetTitleID(), version);
                        break;
                    }
                }
                if (version != 0) {
                    break;
                }
            }
        }
        LOG_WARNING(Service_ACC, "[OpenPak] BindRunningApplication program={:016x} version={:08x}",
                    program_id, version);
        OpenPak::Session::SetApplication(std::format("{:016x}", program_id),
                                         std::format("{:08x}", version));
    }

    IPC::ResponseBuilder rb{ctx, 2, 0, 1};
    rb.Push(ResultSuccess);
    rb.PushIpcInterface<IManagerForApplication>(ctx, system, profile_manager);
}

void Module::Interface::IsUserAccountSwitchLocked(HLERequestContext& ctx) {
    LOG_DEBUG(Service_ACC, "called");
    FileSys::NACP nacp;
    const auto res = system.GetAppLoader().ReadControlData(nacp);

    bool is_locked = false;

    if (res != Loader::ResultStatus::Success) {
        const FileSys::PatchManager pm{system.GetApplicationProcessProgramID(),
                                       system.GetFileSystemController(),
                                       system.GetContentProvider()};
        const auto nacp_unique = pm.GetControlMetadata().first;

        if (nacp_unique != nullptr) {
            is_locked = nacp_unique->GetUserAccountSwitchLock();
        } else {
            LOG_ERROR(Service_ACC, "nacp_unique is null!");
        }
    } else {
        is_locked = nacp.GetUserAccountSwitchLock();
    }

    IPC::ResponseBuilder rb{ctx, 3};
    rb.Push(ResultSuccess);
    rb.Push(is_locked);
}

void Module::Interface::InitializeApplicationInfoV2(HLERequestContext& ctx) {
    LOG_WARNING(Service_ACC, "(STUBBED) called");

    replace_open_users = true;

    IPC::ResponseBuilder rb{ctx, 2};
    rb.Push(ResultSuccess);
}

void Module::Interface::BeginUserRegistration(HLERequestContext& ctx) {
    const auto user_id = Common::UUID::MakeRandom();
    profile_manager->CreateNewUser(user_id, "Eden");

    LOG_INFO(Service_ACC, "called, uuid={}", user_id.FormattedString());

    IPC::ResponseBuilder rb{ctx, 6};
    rb.Push(ResultSuccess);
    rb.PushRaw(user_id);
}

void Module::Interface::CompleteUserRegistration(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    Common::UUID user_id = rp.PopRaw<Common::UUID>();

    LOG_INFO(Service_ACC, "called, uuid={}", user_id.FormattedString());

    profile_manager->WriteUserSaveFile();

    // OpenPak: link the setup's account to this new firmware user in the background (it returns at
    // once and never blocks on the network). No-op when OpenPak is off or nobody is signed in.
    OpenPak::OnFirmwareUserRegistered(user_id.RawString());

    IPC::ResponseBuilder rb{ctx, 2};
    rb.Push(ResultSuccess);
}

void Module::Interface::DeleteUser(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    Common::UUID user_id = rp.PopRaw<Common::UUID>();
    LOG_INFO(Service_ACC, "called, uuid={}", user_id.FormattedString());
    if (!profile_manager->RemoveUser(user_id)) {
        LOG_ERROR(Service_ACC, "Failed to delete user with uuid={}", user_id.RawString());
        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(1U);
        return;
    }
    IPC::ResponseBuilder rb{ctx, 2};
    rb.Push(ResultSuccess);
}

void Module::Interface::SetUserPosition(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};

    u64 position = rp.Pop<u64>();
    Common::UUID user_id = rp.PopRaw<Common::UUID>();

    LOG_DEBUG(Service_ACC, "called, position={} user_id={}", position, user_id.FormattedString());

    profile_manager->SetUserPosition(position, user_id);

    IPC::ResponseBuilder rb{ctx, 2};
    rb.Push(ResultSuccess);
}

void Module::Interface::GetProfileEditor(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    Common::UUID user_id = rp.PopRaw<Common::UUID>();

    LOG_DEBUG(Service_ACC, "called, user_id=0x{}", user_id.RawString());

    IPC::ResponseBuilder rb{ctx, 2, 0, 1};
    rb.Push(ResultSuccess);
    rb.PushIpcInterface<IProfileEditor>(ctx, system, user_id, *profile_manager);
}

void Module::Interface::GetBaasAccountAdministrator(HLERequestContext &ctx) {
    IPC::RequestParser rp{ctx};
    const auto uuid = rp.PopRaw<Common::UUID>();

    LOG_INFO(Service_ACC, "called, uuid=0x{}", uuid.RawString());

    IPC::ResponseBuilder rb{ctx, 2, 0, 1};
    rb.Push(ResultSuccess);
    rb.PushIpcInterface<IAdministrator>(ctx, system, profile_manager, module->worker, uuid);
}

void Module::Interface::ListQualifiedUsers(HLERequestContext& ctx) {
    LOG_DEBUG(Service_ACC, "called");

    // All users should be qualified. We don't actually have parental control or anything to do with
    // nintendo online currently. We're just going to assume the user running the game has access to
    // the game regardless of parental control settings.
    ctx.WriteBuffer(profile_manager->GetAllUsers());
    IPC::ResponseBuilder rb{ctx, 2};
    rb.Push(ResultSuccess);
}

void Module::Interface::ListOpenContextStoredUsers(HLERequestContext& ctx) {
    LOG_DEBUG(Service_ACC, "called");

    ctx.WriteBuffer(profile_manager->GetStoredOpenedUsers());
    IPC::ResponseBuilder rb{ctx, 2};
    rb.Push(ResultSuccess);
}

void Module::Interface::StoreSaveDataThumbnailApplication(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    const auto uuid = rp.PopRaw<Common::UUID>();

    LOG_WARNING(Service_ACC, "(STUBBED) called, uuid=0x{}", uuid.RawString());

    // TODO(ogniK): Check if application ID is zero on acc initialize. As we don't have a reliable
    // way of confirming things like the TID, we're going to assume a non zero value for the time
    // being.
    constexpr u64 tid{1};
    StoreSaveDataThumbnail(ctx, uuid, tid);
}

void Module::Interface::GetBaasAccountManagerForSystemService(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    const auto uuid = rp.PopRaw<Common::UUID>();

    LOG_INFO(Service_ACC, "called, uuid=0x{}", uuid.RawString());

    IPC::ResponseBuilder rb{ctx, 2, 0, 1};
    rb.Push(ResultSuccess);
    rb.PushIpcInterface<IManagerForSystemService>(ctx, system, uuid, module->worker);
}

void Module::Interface::StoreSaveDataThumbnailSystem(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    const auto uuid = rp.PopRaw<Common::UUID>();
    const auto tid = rp.Pop<u64_le>();

    LOG_WARNING(Service_ACC, "(STUBBED) called, uuid=0x{}, tid={:016X}", uuid.RawString(), tid);
    StoreSaveDataThumbnail(ctx, uuid, tid);
}

void Module::Interface::LoadSaveDataThumbnail(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    const auto uuid = rp.PopRaw<Common::UUID>();
    const auto application_id = rp.Pop<u64_le>();

    Result result = Account::ResultSaveDataThumbnailNotFound;
    if (application_id == 0) {
        result = Account::ResultInvalidApplication;
    } else if (uuid.IsInvalid()) {
        result = Account::ResultInvalidUserId;
    } else if (ctx.GetWriteBufferSize() == 0) {
        result = Account::ResultNullptr;
    }
    LOG_DEBUG(Service_ACC, "called, application_id={:016X}, result={:#x}", application_id,
              result.raw);
    IPC::ResponseBuilder rb{ctx, 2};
    rb.Push(result);
}

void Module::Interface::GetPinCodeLength(HLERequestContext& ctx) {
    LOG_WARNING(Service_ACC, "(STUBBED) called");

    IPC::ResponseBuilder rb{ctx, 3};
    rb.Push(ResultSuccess);
    rb.Push<u32>(0);
}

void Module::Interface::StoreSaveDataThumbnail(HLERequestContext& ctx, const Common::UUID& uuid,
                                               const u64 tid) {
    IPC::ResponseBuilder rb{ctx, 2};

    if (tid == 0) {
        LOG_ERROR(Service_ACC, "TitleID is not valid!");
        rb.Push(Account::ResultInvalidApplication);
        return;
    }

    if (uuid.IsInvalid()) {
        LOG_ERROR(Service_ACC, "User ID is not valid!");
        rb.Push(Account::ResultInvalidUserId);
        return;
    }
    const auto thumbnail_size = ctx.GetReadBufferSize();
    if (thumbnail_size != THUMBNAIL_SIZE) {
        LOG_ERROR(Service_ACC, "Buffer size is empty! size={:X} expecting {:X}", thumbnail_size,
                  THUMBNAIL_SIZE);
        rb.Push(Account::ResultInvalidArrayLength);
        return;
    }

    // TODO(ogniK): Construct save data thumbnail
    rb.Push(ResultSuccess);
}

void Module::Interface::TrySelectUserWithoutInteractionDeprecated(HLERequestContext& ctx) {
    LOG_DEBUG(Service_ACC, "called");
    // A u8 is passed into this function which we can safely ignore. It's to determine if we have
    // access to use the network or not by the looks of it
    IPC::ResponseBuilder rb{ctx, 6};
    if (profile_manager->GetUserCount() != 1) {
        rb.Push(ResultSuccess);
        rb.PushRaw(Common::InvalidUUID);
        return;
    }

    const auto user_list = profile_manager->GetAllUsers();
    if (std::ranges::all_of(user_list, [](const auto& user) { return user.IsInvalid(); })) {
        rb.Push(ResultUnknown); // TODO(ogniK): Find the correct error code
        rb.PushRaw(Common::InvalidUUID);
        return;
    }

    // Select the first user we have
    rb.Push(ResultSuccess);
    rb.PushRaw(profile_manager->GetUser(0)->uuid);
}

void Module::Interface::TrySelectUserWithoutInteraction(HLERequestContext& ctx) {
    LOG_DEBUG(Service_ACC, "called");
    // A u8 is passed into this function which we can safely ignore. It's to determine if we have
    // access to use the network or not by the looks of it
    IPC::ResponseBuilder rb{ctx, 6};
    if (profile_manager->GetUserCount() != 1) {
        rb.Push(ResultSuccess);
        rb.PushRaw(Common::InvalidUUID);
        return;
    }

    const auto user_list = profile_manager->GetAllUsers();
    if (std::ranges::all_of(user_list, [](const auto& user) { return user.IsInvalid(); })) {
        rb.Push(ResultUnknown); // TODO(ogniK): Find the correct error code
        rb.PushRaw(Common::InvalidUUID);
        return;
    }

    // Select the first user we have
    rb.Push(ResultSuccess);
    rb.PushRaw(profile_manager->GetUser(0)->uuid);
}

Module::Module(Core::System& system)
    : worker{std::make_shared<OpenPak::AsyncWorker>(system, "acc:OpenPak")} {}

Module::~Module() = default;

Module::Interface::Interface(std::shared_ptr<Module> module_,
                             std::shared_ptr<ProfileManager> profile_manager_,
                             Core::System& system_, const char* name)
    : ServiceFramework{system_, name}, module{std::move(module_)},
      profile_manager{std::move(profile_manager_)} {}

Module::Interface::~Interface() = default;

class ACC_AA final : public Module::Interface {
public:
    explicit ACC_AA(std::shared_ptr<Module> module_, std::shared_ptr<ProfileManager> profile_manager_, Core::System& system_)
        : Interface(std::move(module_), std::move(profile_manager_), system_, "acc:aa") {
        // clang-format off
        static const FunctionInfo functions[] = {
            {0, nullptr, "EnsureCacheAsync"},
            {1, nullptr, "LoadCache"},
            {2, nullptr, "GetDeviceAccountId"},
            {50, nullptr, "RegisterNotificationTokenAsync"},   // 1.0.0 - 6.2.0
            {51, nullptr, "UnregisterNotificationTokenAsync"}, // 1.0.0 - 6.2.0
        };
        // clang-format on
        RegisterHandlers(functions);
    }
    ~ACC_AA() override = default;
};

class ACC_SU final : public Module::Interface {
public:
    explicit ACC_SU(std::shared_ptr<Module> module_, std::shared_ptr<ProfileManager> profile_manager_, Core::System& system_)
        : Interface(std::move(module_), std::move(profile_manager_), system_, "acc:su") {
        // clang-format off
        static const FunctionInfo functions[] = {
            {0, &ACC_SU::GetUserCount, "GetUserCount"},
            {1, &ACC_SU::GetUserExistence, "GetUserExistence"},
            {2, &ACC_SU::ListAllUsers, "ListAllUsers"},
            {3, &ACC_SU::ListOpenUsers, "ListOpenUsers"},
            {4, &ACC_SU::GetLastOpenedUser, "GetLastOpenedUser"},
            {5, &ACC_SU::GetProfile, "GetProfile"},
            {6, nullptr, "GetProfileDigest"},
            {50, &ACC_SU::IsUserRegistrationRequestPermitted, "IsUserRegistrationRequestPermitted"},
            {51, &ACC_SU::TrySelectUserWithoutInteractionDeprecated, "TrySelectUserWithoutInteractionDeprecated"},
            {52, &ACC_SU::TrySelectUserWithoutInteraction, "TrySelectUserWithoutInteraction"}, // 19.0.0+
            {60, &ACC_SU::ListOpenContextStoredUsers, "ListOpenContextStoredUsers"},
            {99, nullptr, "DebugActivateOpenContextRetention"},
            {100, nullptr, "GetUserRegistrationNotifier"},
            {101, &ACC_SU::GetUserStateChangeNotifier, "GetUserStateChangeNotifier"},
            {102, &ACC_SU::GetBaasAccountManagerForSystemService, "GetBaasAccountManagerForSystemService"},
            {103, nullptr, "GetBaasUserAvailabilityChangeNotifier"},
            {104, nullptr, "GetProfileUpdateNotifier"},
            {105, nullptr, "CheckNetworkServiceAvailabilityAsync"},
            {106, nullptr, "GetProfileSyncNotifier"},
            {110, &ACC_SU::StoreSaveDataThumbnailSystem, "StoreSaveDataThumbnail"},
            {111, nullptr, "ClearSaveDataThumbnail"},
            {112, &ACC_SU::LoadSaveDataThumbnail, "LoadSaveDataThumbnail"},
            {113, nullptr, "GetSaveDataThumbnailExistence"},
            {120, nullptr, "ListOpenUsersInApplication"},
            {130, nullptr, "ActivateOpenContextRetention"},
            {140, &ACC_SU::ListQualifiedUsers, "ListQualifiedUsers"},
            {150, nullptr, "AuthenticateApplicationAsync"},
            {151, nullptr, "EnsureSignedDeviceIdentifierCacheForNintendoAccountAsync"},
            {152, nullptr, "LoadSignedDeviceIdentifierCacheForNintendoAccount"},
            {190, nullptr, "GetUserLastOpenedApplication"},
            {191, nullptr, "ActivateOpenContextHolder"},
            {200, &ACC_SU::BeginUserRegistration, "BeginUserRegistration"},
            {201, &ACC_SU::CompleteUserRegistration, "CompleteUserRegistration"},
            {202, nullptr, "CancelUserRegistration"},
            {203, &ACC_SU::DeleteUser, "DeleteUser"},
            {204, &ACC_SU::SetUserPosition, "SetUserPosition"},
            {205, &ACC_SU::GetProfileEditor, "GetProfileEditor"},
            {206, nullptr, "CompleteUserRegistrationForcibly"},
            {210, nullptr, "CreateFloatingRegistrationRequest"},
            {211, nullptr, "CreateProcedureToRegisterUserWithNintendoAccount"},
            {212, nullptr, "ResumeProcedureToRegisterUserWithNintendoAccount"},
            {230, nullptr, "AuthenticateServiceAsync"},
            {250, &ACC_SU::GetBaasAccountAdministrator, "GetBaasAccountAdministrator"},
            {290, nullptr, "ProxyProcedureForGuestLoginWithNintendoAccount"},
            {291, nullptr, "ProxyProcedureForFloatingRegistrationWithNintendoAccount"},
            {299, nullptr, "SuspendBackgroundDaemon"},
            {400, nullptr, "SetPinCode"}, // 18.0.0+
            {401, &ACC_SU::GetPinCodeLength, "GetPinCodeLength"}, // 18.0.0+
            {402, nullptr, "GetPinCode"}, // 18.0.0+
            {403, nullptr, "GetPinCodeParity"},
            {404, nullptr, "VerifyPinCode"},
            {405, nullptr, "IsPinCodeVerificationForbidden"},
            {410, nullptr, "GetPinCodeErrorCount"}, // 18.0.0+
            {411, nullptr, "ResetPinCodeErrorCount"}, // 18.0.0+
            {412, nullptr, "IncrementPinCodeErrorCount"}, // 18.0.0+
            {900, nullptr, "SetUserUnqualifiedForDebug"},
            {901, nullptr, "UnsetUserUnqualifiedForDebug"},
            {902, nullptr, "ListUsersUnqualifiedForDebug"},
            {910, nullptr, "RefreshFirmwareSettingsForDebug"},
            {997, nullptr, "DebugInvalidateTokenCacheForUser"},
            {998, nullptr, "DebugSetUserStateClose"},
            {999, nullptr, "DebugSetUserStateOpen"},
        };
        // clang-format on

        RegisterHandlers(functions);
    }
    ~ACC_SU() override = default;
};

class ACC_U0 final : public Module::Interface {
public:
    ACC_U0(std::shared_ptr<Module> module_, std::shared_ptr<ProfileManager> profile_manager_, Core::System& system_)
        : Interface(std::move(module_), std::move(profile_manager_), system_, "acc:u0") {
        // clang-format off
        static const FunctionInfo functions[] = {
            {0, &ACC_U0::GetUserCount, "GetUserCount"},
            {1, &ACC_U0::GetUserExistence, "GetUserExistence"},
            {2, &ACC_U0::ListAllUsers, "ListAllUsers"},
            {3, &ACC_U0::ListOpenUsers, "ListOpenUsers"},
            {4, &ACC_U0::GetLastOpenedUser, "GetLastOpenedUser"},
            {5, &ACC_U0::GetProfile, "GetProfile"},
            {6, nullptr, "GetProfileDigest"}, // 3.0.0+
            {50, &ACC_U0::IsUserRegistrationRequestPermitted, "IsUserRegistrationRequestPermitted"},
            {51, &ACC_U0::TrySelectUserWithoutInteractionDeprecated, "TrySelectUserWithoutInteractionDeprecated"},
            {52, &ACC_U0::TrySelectUserWithoutInteraction, "TrySelectUserWithoutInteraction"},
            {60, &ACC_U0::ListOpenContextStoredUsers, "ListOpenContextStoredUsers"}, // 5.0.0 - 5.1.0
            {99, nullptr, "DebugActivateOpenContextRetention"}, // 6.0.0+
            {100, &ACC_U0::InitializeApplicationInfo, "InitializeApplicationInfo"},
            {101, &ACC_U0::GetBaasAccountManagerForApplication, "GetBaasAccountManagerForApplication"},
            {102, nullptr, "AuthenticateApplicationAsync"},
            {103, nullptr, "CheckNetworkServiceAvailabilityAsync"}, // 4.0.0+
            {110, &ACC_U0::StoreSaveDataThumbnailApplication, "StoreSaveDataThumbnail"},
            {111, nullptr, "ClearSaveDataThumbnail"},
            {120, nullptr, "CreateGuestLoginRequest"},
            {130, nullptr, "LoadOpenContext"}, // 5.0.0+
            {131, &ACC_U0::ListOpenContextStoredUsers, "ListOpenContextStoredUsers"}, // 6.0.0+
            {140, &ACC_U0::InitializeApplicationInfoRestricted, "InitializeApplicationInfoRestricted"}, // 6.0.0+
            {141, &ACC_U0::ListQualifiedUsers, "ListQualifiedUsers"}, // 6.0.0+
            {150, &ACC_U0::IsUserAccountSwitchLocked, "IsUserAccountSwitchLocked"}, // 6.0.0+
            {160, &ACC_U0::InitializeApplicationInfoV2, "InitializeApplicationInfoV2"},
        };
        // clang-format on

        RegisterHandlers(functions);
    }
    ~ACC_U0() override = default;
};

class ACC_U1 final : public Module::Interface {
public:
    ACC_U1(std::shared_ptr<Module> module_, std::shared_ptr<ProfileManager> profile_manager_, Core::System& system_)
        : Interface(std::move(module_), std::move(profile_manager_), system_, "acc:u1") {
        // clang-format off
        static const FunctionInfo functions[] = {
            {0, &ACC_U1::GetUserCount, "GetUserCount"},
            {1, &ACC_U1::GetUserExistence, "GetUserExistence"},
            {2, &ACC_U1::ListAllUsers, "ListAllUsers"},
            {3, &ACC_U1::ListOpenUsers, "ListOpenUsers"},
            {4, &ACC_U1::GetLastOpenedUser, "GetLastOpenedUser"},
            {5, &ACC_U1::GetProfile, "GetProfile"},
            {6, nullptr, "GetProfileDigest"},
            {50, &ACC_U1::IsUserRegistrationRequestPermitted, "IsUserRegistrationRequestPermitted"},
            {51, &ACC_U1::TrySelectUserWithoutInteractionDeprecated, "TrySelectUserWithoutInteractionDeprecated"},
            {52, &ACC_U1::TrySelectUserWithoutInteraction, "TrySelectUserWithoutInteraction"},
            {60, &ACC_U1::ListOpenContextStoredUsers, "ListOpenContextStoredUsers"},
            {99, nullptr, "DebugActivateOpenContextRetention"},
            {100, nullptr, "GetUserRegistrationNotifier"},
            {101, &ACC_U1::GetUserStateChangeNotifier, "GetUserStateChangeNotifier"},
            {102, &ACC_U1::GetBaasAccountManagerForSystemService, "GetBaasAccountManagerForSystemService"},
            {103, nullptr, "GetBaasUserAvailabilityChangeNotifier"},
            {104, nullptr, "GetProfileUpdateNotifier"},
            {105, nullptr, "CheckNetworkServiceAvailabilityAsync"},
            {106, nullptr, "GetProfileSyncNotifier"},
            {110, &ACC_U1::StoreSaveDataThumbnailApplication, "StoreSaveDataThumbnail"},
            {111, nullptr, "ClearSaveDataThumbnail"},
            {112, &ACC_U1::LoadSaveDataThumbnail, "LoadSaveDataThumbnail"},
            {113, nullptr, "GetSaveDataThumbnailExistence"},
            {120, nullptr, "ListOpenUsersInApplication"},
            {130, nullptr, "ActivateOpenContextRetention"},
            {140, &ACC_U1::ListQualifiedUsers, "ListQualifiedUsers"},
            {150, nullptr, "AuthenticateApplicationAsync"},
            {151, nullptr, "EnsureSignedDeviceIdentifierCacheForNintendoAccountAsync"},
            {152, nullptr, "LoadSignedDeviceIdentifierCacheForNintendoAccount"},
            {190, nullptr, "GetUserLastOpenedApplication"},
            {191, nullptr, "ActivateOpenContextHolder"},
            {401, &ACC_U1::GetPinCodeLength, "GetPinCodeLength"}, // 18.0.0+
            {402, nullptr, "GetPinCode"}, // 18.0.0+
            {997, nullptr, "DebugInvalidateTokenCacheForUser"},
            {998, nullptr, "DebugSetUserStateClose"},
            {999, nullptr, "DebugSetUserStateOpen"},
        };
        // clang-format on

        RegisterHandlers(functions);
    }
    ~ACC_U1() override = default;
};

class DAUTH_0 final : public ServiceFramework<DAUTH_0> {
public:
    explicit DAUTH_0(Core::System& system_) : ServiceFramework{system_, "dauth:0"} {
        // clang-format off
        static const FunctionInfo functions[] = {
            {0, nullptr, "EnsureAuthenticationTokenCacheAsync"},
            {1, nullptr, "LoadAuthenticationTokenCache"},
            {2, nullptr, "InvalidateAuthenticationTokenCache"},
            {3, nullptr, "IsDeviceAuthenticationTokenCacheAvailable"},
            {10, nullptr, "EnsureEdgeTokenCacheAsync"},
            {11, nullptr, "LoadEdgeTokenCache"},
            {12, nullptr, "InvalidateEdgeTokenCache"},
            {13, nullptr, "IsEdgeTokenCacheAvailable"},
            {20, nullptr, "EnsureApplicationAuthenticationCacheAsync"},
            {21, nullptr, "LoadApplicationAuthenticationTokenCache"},
            {22, nullptr, "LoadApplicationNetworkServiceClientConfigCache"},
            {23, nullptr, "IsApplicationAuthenticationCacheAvailable"},
            {24, nullptr, "InvalidateApplicationAuthenticationCache"},
            {30, nullptr, "EnsureGameCardAuthenticationCacheAsync"},
            {31, nullptr, "LoadGameCardAuthenticationTokenCache"},
            {32, nullptr, "IsGameCardAuthenticationCacheAvailable"},
            {33, nullptr, "InvalidateGameCardAuthenticationCache"},
            {1000, nullptr, "GetInactiveElicenseUsedEvent"},
            {9000, nullptr, "ImportVirtualClientCertificate"},
            {9010, nullptr, "DeleteVirtualClientCertificate"},
        };
        // clang-format on
        RegisterHandlers(functions);
    }
};

class ACC_E final : public Module::Interface {
public:
    explicit ACC_E(std::shared_ptr<Module> module_, std::shared_ptr<ProfileManager> profile_manager_, Core::System& system_)
        : Interface(std::move(module_), std::move(profile_manager_), system_, "acc:e") {
        // clang-format off
        static const FunctionInfo functions[] = {
            { 0, nullptr, "GetUserCount"},
            { 1, nullptr, "GetUserExistence"},
            { 2, nullptr, "ListAllUsers"},
            { 3, nullptr, "ListOpenUsers"},
            { 4, nullptr, "GetLastOpenedUser"},
            { 5, nullptr, "GetProfile"},
            { 6, nullptr, "GetProfileDigest"},
            { 50, nullptr, "IsUserRegistrationRequestPermitted"},
            { 51, nullptr, "TrySelectUserWithoutInteractionDeprecated"},
            { 52, nullptr, "TrySelectUserWithoutInteraction"},
            { 99, nullptr, "DebugActivateOpenContextRetention"},
            { 100, nullptr, "GetUserRegistrationNotifier"},
            {101, &ACC_E::GetUserStateChangeNotifier, "GetUserStateChangeNotifier"},
            { 102, nullptr, "GetBaasAccountManagerForSystemService"},
            { 103, nullptr, "GetBaasUserAvailabilityChangeNotifier"},
            { 104, nullptr, "GetProfileUpdateNotifier"},
            { 105, nullptr, "CheckNetworkServiceAvailabilityAsync"},
            { 106, nullptr, "GetProfileSyncNotifier"},
            { 110, nullptr, "StoreSaveDataThumbnail"},
            { 111, nullptr, "ClearSaveDataThumbnail"},
            { 112, &ACC_E::LoadSaveDataThumbnail, "LoadSaveDataThumbnail"},
            { 113, nullptr, "GetSaveDataThumbnailExistence"},
            { 120, nullptr, "ListOpenUsersInApplication"},
            { 130, nullptr, "ActivateOpenContextRetention"},
            { 140, nullptr, "ListQualifiedUsers"},
            { 151, nullptr, "EnsureSignedDeviceIdentifierCacheForNintendoAccountAsync"},
            { 152, nullptr, "LoadSignedDeviceIdentifierCacheForNintendoAccount"},
            { 170, nullptr, "GetNasOp2MembershipStateChangeNotifier"},
            { 191, nullptr, "UpdateNotificationReceiverInfo"},
            { 200, nullptr, "BeginUserRegistration"},
            { 201, nullptr, "CompleteUserRegistration"},
            { 202, nullptr, "CancelUserRegistration"},
            { 203, nullptr, "DeleteUser"},
            { 204, nullptr, "SetUserPosition"},
            { 205, nullptr, "GetProfileEditor"},
            { 206, nullptr, "CompleteUserRegistrationForcibly"},
            { 210, nullptr, "CreateFloatingRegistrationRequest"},
            { 211, nullptr, "CreateProcedureToRegisterUserWithNintendoAccount"},
            { 212, nullptr, "ResumeProcedureToRegisterUserWithNintendoAccount"},
            { 213, nullptr, "CreateProcedureToCreateUserWithNintendoAccount"},
            { 214, nullptr, "ResumeProcedureToCreateUserWithNintendoAccount"},
            { 215, nullptr, "ResumeProcedureToCreateUserWithNintendoAccountAfterApplyResponse"},
            { 230, nullptr, "AuthenticateServiceAsync"},
            { 250, nullptr, "GetBaasAccountAdministrator"},
            { 251, nullptr, "SynchronizeNetworkServiceAccountsSnapshotAsync"},
            { 290, nullptr, "ProxyProcedureForGuestLoginWithNintendoAccount"},
            { 291, nullptr, "ProxyProcedureForFloatingRegistrationWithNintendoAccount"},
            { 292, nullptr, "ProxyProcedureForDeviceMigrationAuthenticatingOperatingUser"},
            { 293, nullptr, "ProxyProcedureForDeviceMigrationDownload"},
            { 299, nullptr, "SuspendBackgroundDaemon"},
            { 350, nullptr, "CreateDeviceMigrationUserExportRequest"},
            { 351, nullptr, "UploadNasCredential"},
            { 352, nullptr, "CreateDeviceMigrationUserImportRequest"},
            { 353, nullptr, "DeleteUserMigrationSaveData"},
            { 400, nullptr, "SetPinCode"},
            { 401, nullptr, "GetPinCodeLength"},
            { 402, nullptr, "GetPinCode"},
            { 403, nullptr, "GetPinCodeParity"},
            { 404, nullptr, "VerifyPinCode"},
            { 405, nullptr, "IsPinCodeVerificationForbidden"},
            { 410, nullptr, "GetPinCodeErrorCount"},
            { 411, nullptr, "ResetPinCodeErrorCount"},
            { 412, nullptr, "IncrementPinCodeErrorCount"},
            { 413, nullptr, "SetPinCodeErrorCount"},
            { 420, nullptr, "SetStartPenaltyTime"},
            { 421, nullptr, "GetStartPenaltyTime"},
            { 900, nullptr, "SetUserUnqualifiedForDebug"},
            { 901, nullptr, "UnsetUserUnqualifiedForDebug"},
            { 902, nullptr, "ListUsersUnqualifiedForDebug"},
            { 910, nullptr, "RefreshFirmwareSettingsForDebug"},
            { 997, nullptr, "DebugInvalidateTokenCacheForUser"},
            { 998, nullptr, "DebugSetUserStateClose"},
            { 999, nullptr, "DebugSetUserStateOpen"},
            { 1000, nullptr, "CreateIAccountEntityServiceForApplication"},
            { 1100, nullptr, "CreateIUserStateManager"},
            { 10050, nullptr, "IsUserRegistrationRequestPermittedForAccountPolicy"},
            { 10105, nullptr, "CheckNetworkServiceAvailabilityAsyncForAccountPolicy"},
        };
        // clang-format on
        RegisterHandlers(functions);
    }
};

class ACC_E_U1 final : public Module::Interface {
public:
    explicit ACC_E_U1(std::shared_ptr<Module> module_, std::shared_ptr<ProfileManager> profile_manager_, Core::System& system_)
        : Interface(std::move(module_), std::move(profile_manager_), system_, "acc:e:u1") {
        // clang-format off
        static const FunctionInfo functions[] = {
            {0, nullptr, "GetUserCount"},
            {1, nullptr, "GetUserExistence"},
            {2, nullptr, "ListAllUsers"},
            {3, nullptr, "ListOpenUsers"},
            {4, nullptr, "GetLastOpenedUser"},
            {5, nullptr, "GetProfile"},
            {6, nullptr, "GetProfileDigest"},
            {50, nullptr, "IsUserRegistrationRequestPermitted"},
            {51, nullptr, "TrySelectUserWithoutInteractionDeprecated"},
            {99, nullptr, "DebugActivateOpenContextRetention"},
            {100, nullptr, "GetUserRegistrationNotifier"},
            {101, &ACC_E_U1::GetUserStateChangeNotifier, "GetUserStateChangeNotifier"},
            {102, nullptr, "GetBaasAccountManagerForSystemService"},
            {103, nullptr, "GetBaasUserAvailabilityChangeNotifier"},
            {104, nullptr, "GetProfileUpdateNotifier"},
            {105, nullptr, "CheckNetworkServiceAvailabilityAsync"},
            {106, nullptr, "GetProfileSyncNotifier"},
            {110, nullptr, "StoreSaveDataThumbnail"},
            {111, nullptr, "ClearSaveDataThumbnail"},
            {112, &ACC_E_U1::LoadSaveDataThumbnail, "LoadSaveDataThumbnail"},
            {113, nullptr, "GetSaveDataThumbnailExistence"},
            {120, nullptr, "ListOpenUsersInApplication"},
            {130, nullptr, "ActivateOpenContextRetention"},
            {140, nullptr, "ListQualifiedUsers"},
            {151, nullptr, "EnsureSignedDeviceIdentifierCacheForNintendoAccountAsync"},
            {152, nullptr, "LoadSignedDeviceIdentifierCacheForNintendoAccount"},
            {170, nullptr, "GetNasOp2MembershipStateChangeNotifier"},
            {191, nullptr, "UpdateNotificationReceiverInfo"},
            {997, nullptr, "DebugInvalidateTokenCacheForUser"},
            {998, nullptr, "DebugSetUserStateClose"},
            {999, nullptr, "DebugSetUserStateOpen"},
        };
        // clang-format on
        RegisterHandlers(functions);
    }
};

class ACC_E_U2 final : public Module::Interface {
public:
    explicit ACC_E_U2(std::shared_ptr<Module> module_, std::shared_ptr<ProfileManager> profile_manager_, Core::System& system_)
        : Interface(std::move(module_), std::move(profile_manager_), system_, "acc:e:u2") {
        // clang-format off
        static const FunctionInfo functions[] = {
            {0, nullptr, "GetUserCount"},
            {1, nullptr, "GetUserExistence"},
            {2, nullptr, "ListAllUsers"},
            {3, nullptr, "ListOpenUsers"},
            {4, nullptr, "GetLastOpenedUser"},
            {5, nullptr, "GetProfile"},
            {6, nullptr, "GetProfileDigest"},
            {50, nullptr, "#IsUserRegistrationRequestPermitted"},
            {51, nullptr, "TrySelectUserWithoutInteractionDeprecated"},
            {52, nullptr, "TrySelectUserWithoutInteraction"},
            {99, nullptr, "DebugActivateOpenContextRetention"},
            {100, nullptr, "GetUserRegistrationNotifier"},
            {101, &ACC_E_U2::GetUserStateChangeNotifier, "GetUserStateChangeNotifier"},
            {102, nullptr, "GetBaasAccountManagerForSystemService"},
            {103, nullptr, "GetBaasUserAvailabilityChangeNotifier"},
            {104, nullptr, "GetProfileUpdateNotifier"},
            {105, nullptr, "CheckNetworkServiceAvailabilityAsync"},
            {106, nullptr, "GetProfileSyncNotifier"},
            {110, nullptr, "StoreSaveDataThumbnail"},
            {111, nullptr, "ClearSaveDataThumbnail"},
            {112, &ACC_E_U2::LoadSaveDataThumbnail, "LoadSaveDataThumbnail"},
            {113, nullptr, "GetSaveDataThumbnailExistence"},
            {120, nullptr, "ListOpenUsersInApplication"},
            {130, nullptr, "ActivateOpenContextRetention"},
            {140, nullptr, "ListQualifiedUsers"},
            {151, nullptr, "EnsureSignedDeviceIdentifierCacheForNintendoAccountAsync"},
            {152, nullptr, "LoadSignedDeviceIdentifierCacheForNintendoAccount"},
            {170, nullptr, "GetNasOp2MembershipStateChangeNotifier"},
            {191, nullptr, "UpdateNotificationReceiverInfo"},
            {205, nullptr, "GetProfileEditor"},
            {401, nullptr, "GetPinCodeLength"},
            {402, nullptr, "GetPinCode"},
            {403, nullptr, "GetPinCodeParity"},
            {404, nullptr, "VerifyPinCode"},
            {405, nullptr, "IsPinCodeVerificationForbidden"},
            {997, nullptr, "DebugInvalidateTokenCacheForUser"},
            {998, nullptr, "DebugSetUserStateClose"},
            {999, nullptr, "DebugSetUserStateOpen"},
        };
        // clang-format on
        RegisterHandlers(functions);
    }
};

void LoopProcess(Core::System& system) {
    auto module = std::make_shared<Module>(system);
    auto profile_manager = std::make_shared<ProfileManager>();
    auto server_manager = std::make_unique<ServerManager>(system);

    // OpenPak: name the firmware user acc has open, as the 32-hex uid the session keys identities
    // by. Asked each time it matters, so a user switch is noticed wherever it happens.
    OpenPak::Platform::SetProfileSource([profile_manager]() -> std::string {
        const auto uuid = profile_manager->GetLastOpenedUser();
        return uuid.IsInvalid() ? std::string{} : uuid.RawString();
    });

    server_manager->RegisterNamedService("acc:aa", std::make_shared<ACC_AA>(module, profile_manager, system));
    server_manager->RegisterNamedService("acc:su", std::make_shared<ACC_SU>(module, profile_manager, system));
    server_manager->RegisterNamedService("acc:u0", std::make_shared<ACC_U0>(module, profile_manager, system));
    server_manager->RegisterNamedService("acc:u1", std::make_shared<ACC_U1>(module, profile_manager, system));

    server_manager->RegisterNamedService("acc:e", std::make_shared<ACC_E>(module, profile_manager, system));
    server_manager->RegisterNamedService("acc:e:u1", std::make_shared<ACC_E_U1>(module, profile_manager, system));
    server_manager->RegisterNamedService("acc:e:u2", std::make_shared<ACC_E_U2>(module, profile_manager, system));

    server_manager->RegisterNamedService("dauth:0", std::make_shared<DAUTH_0>(system));
    ServerManager::RunServer(std::move(server_manager));
}

} // namespace Service::Account
