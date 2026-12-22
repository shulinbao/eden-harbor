// SPDX-FileCopyrightText: 2026 tobagin
// SPDX-License-Identifier: AGPL-3.0-only

#include <array>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

#include <openssl/sha.h>

#include "common/fs/path_util.h"
#include "common/logging.h"
#include "core/openpak/secret_store.h"
#include "frontend_common/secret_store.h"

namespace FrontendCommon {

namespace {

// The console namespace is the first 16 hex chars of the SHA-256 of this NAND's path, so two
// consoles (NANDs) on one host never share credentials, while the name stays short and holds no
// path separators. The function is asked at each use, so it follows the current NAND.
std::string ResolveSecretNamespace() {
    const std::string nand = Common::FS::GetEdenPathString(Common::FS::EdenPath::NANDDir);
    std::array<unsigned char, SHA256_DIGEST_LENGTH> digest{};
    SHA256(reinterpret_cast<const unsigned char*>(nand.data()), nand.size(), digest.data());
    static constexpr char kHex[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(digest.size() * 2);
    for (const unsigned char byte : digest) {
        hex.push_back(kHex[byte >> 4]);
        hex.push_back(kHex[byte & 0x0f]);
    }
    return "console-" + hex.substr(0, 16);
}

// Some stores answer but cannot keep anything (a keyring nobody unlocks, a vendor keymaster whose
// keys then fail): find out at boot, not at the first sign-in.
bool RoundTrip(OpenPak::SecretStore& store) {
    constexpr std::string_view key = "openpak-secret-probe";
    // JSON with escaped quotes: the shape GNOME Keyring was seen to lose.
    constexpr std::string_view probe = R"({"probe":"a \"quoted\" value","n":1234})";
    const bool works = store.Store(key, probe) && store.Load(key) == probe;
    store.Erase(key);
    return works && !store.Load(key).has_value();
}

} // namespace

bool InstallSecretStore() {
    // Before anything reads a secret: each console (NAND) keeps its own.
    OpenPak::SetSecretNamespace([] { return ResolveSecretNamespace(); });

    static std::mutex mutex;
    static std::optional<bool> installed;
    std::scoped_lock lock{mutex};
    if (installed) {
        return *installed;
    }
    if (OpenPak::HasSecretStore()) {
        // The host already chose its store.
        installed = true;
        return true;
    }
    auto store = CreatePlatformSecretStore();
    if (!store) {
        LOG_WARNING(Frontend, "[OpenPak] no password store on this system; OpenPak keeps its "
                              "credentials in memory only");
        installed = false;
        OpenPak::SetSecretStoreDecided();
        return false;
    }
    if (!RoundTrip(*store)) {
        LOG_WARNING(Frontend, "[OpenPak] the password store failed a store/load/erase check; "
                              "OpenPak keeps its credentials in memory only");
        installed = false;
        OpenPak::SetSecretStoreDecided();
        return false;
    }
    OpenPak::SetSecretStore(std::move(store));
    LOG_INFO(Frontend, "[OpenPak] credentials in the system password store (round trip ok)");
    installed = true;
    return true;
}

} // namespace FrontendCommon
