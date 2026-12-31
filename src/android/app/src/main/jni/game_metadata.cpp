// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/android/android_common.h"
#include "core/core.h"
#include "core/file_sys/card_image.h"
#include "core/file_sys/content_archive.h"
#include "core/file_sys/fs_filesystem.h"
#include "core/file_sys/nca_metadata.h"
#include "core/file_sys/patch_manager.h"
#include "core/file_sys/registered_cache.h"
#include "core/file_sys/submission_package.h"
#include "core/loader/loader.h"
#include "core/loader/nro.h"
#include "native.h"

struct RomMetadata {
    std::string title;
    u64 programId;
    std::string developer;
    std::string version;
    u32 titleVersion;
    std::vector<u8> icon;
    std::vector<u8> banner;
    std::vector<u8> logo;
    bool isHomebrew;
};
static ::Common::unordered_map<std::string, RomMetadata> m_rom_metadata_cache;

/// The CNMT title version (u32) of the applied update, else the base, for a game the list reads
/// straight from a file. Mirrors acc.cpp's GetBaasAccountManagerForApplication CNMT fallback: it
/// walks the container's Meta NCA (update first, then base) and parses its `.cnmt`.
static u32 ReadTitleVersionFromFile(const FileSys::VirtualFile& file, u64 program_id) {
    const auto read_meta = [program_id](FileSys::NSP& nsp) -> u32 {
        const auto ncas = nsp.GetNCAs();
        for (const u64 candidate : {FileSys::GetUpdateTitleID(program_id), program_id}) {
            const auto it = ncas.find(candidate);
            if (it == ncas.end()) {
                continue;
            }
            for (const auto& [type_key, nca] : it->second) {
                if (type_key.second != FileSys::ContentRecordType::Meta) {
                    continue;
                }
                const auto subdirs = nca->GetSubdirectories();
                if (subdirs.empty()) {
                    continue;
                }
                for (const auto& inner : subdirs[0]->GetFiles()) {
                    if (inner->GetExtension() != "cnmt") {
                        continue;
                    }
                    const FileSys::CNMT cnmt(inner);
                    if (cnmt.GetTitleID() == candidate && cnmt.GetTitleVersion() != 0) {
                        return cnmt.GetTitleVersion();
                    }
                }
            }
        }
        return 0;
    };

    {
        FileSys::NSP nsp(file, program_id);
        if (nsp.GetStatus() == Loader::ResultStatus::Success) {
            if (const u32 version = read_meta(nsp); version != 0) {
                return version;
            }
        }
    }
    {
        FileSys::XCI xci(file, program_id);
        if (xci.GetStatus() == Loader::ResultStatus::Success) {
            if (const auto secure = xci.GetSecurePartitionNSP(); secure) {
                if (const u32 version = read_meta(*secure); version != 0) {
                    return version;
                }
            }
        }
    }
    return 0;
}

static RomMetadata CacheRomMetadata(const std::string& path) {
    auto& instance = EmulationSession::GetInstance();
    const auto file = Core::GetGameFileFromPath(instance.System().GetFilesystem(), path);
    if (auto loader = Loader::GetLoader(instance.System(), file, 0, 0); loader) {
        RomMetadata entry;
        loader->ReadTitle(entry.title);
        loader->ReadProgramId(entry.programId);
        loader->ReadIcon(entry.icon);
        loader->ReadBanner(entry.banner);
        loader->ReadLogo(entry.logo);

        const FileSys::PatchManager pm{
            entry.programId,
            instance.System().GetFileSystemController(),
            instance.System().GetContentProvider()
        };
        // aauth needs the CNMT title version (u32) of the version the emulator will actually run:
        // the applied update first (a separate [UPD] file in the load dir, NAND, or SDMC), then the
        // packed update in the container, then the base. GetPatches returns the Update patches with
        // their CNMT numeric_version in the same priority order the emulator applies them, so the
        // first enabled Update patch is the applied one.
        entry.titleVersion = 0;
        {
            FileSys::VirtualFile update_raw;
            loader->ReadUpdateRaw(update_raw);
            for (const auto& patch : pm.GetPatches(update_raw)) {
                if (patch.type == FileSys::PatchType::Update && patch.enabled &&
                    patch.numeric_version != 0) {
                    entry.titleVersion = patch.numeric_version;
                    break;
                }
            }
        }
        if (entry.titleVersion == 0) {
            // No separate update: the container's packed update, else the base's Meta NCA CNMT.
            entry.titleVersion = ReadTitleVersionFromFile(file, entry.programId);
        }

        const auto control = pm.GetControlMetadata();

        if (control.first != nullptr) {
            entry.developer = control.first->GetDeveloperName();
            entry.version = control.first->GetVersionString();
        } else {
            FileSys::NACP nacp{};
            entry.developer = loader->ReadControlData(nacp) == Loader::ResultStatus::Success
                ? nacp.GetDeveloperName()
                : "";
            entry.version = "1.0.0";
        }
        if (loader->GetFileType() == Loader::FileType::NRO) {
            auto loader_nro = reinterpret_cast<Loader::AppLoader_NRO*>(loader.get());
            entry.isHomebrew = loader_nro->IsHomebrew();
        } else {
            entry.isHomebrew = false;
        }
        m_rom_metadata_cache[path] = entry;
        return entry;
    }
    return {};
}

static RomMetadata GetRomMetadata(const std::string& path, bool reload = false) {
    if (reload)
        return CacheRomMetadata(path);
    if (auto it = m_rom_metadata_cache.find(path); it != m_rom_metadata_cache.end())
        return it->second;
    return CacheRomMetadata(path);
}

extern "C" {

jboolean Java_org_yuzu_yuzu_1emu_utils_GameMetadata_getIsValid(JNIEnv* env, jobject obj, jstring jpath) {
    // [Eden Harbor] A content URI that fails this check used to be rejected with no trace: a
    // launcher shortcut then ended in "No game found in arguments or intent". Log the step that
    // rejected it (that URI only, so an ordinary folder scan stays quiet).
    const std::string path = Common::Android::GetJString(env, jpath);
    const bool is_content_uri = path.starts_with("content://");
    if (auto const file = EmulationSession::GetInstance().System().GetFilesystem()->OpenFile(path, FileSys::OpenMode::Read); file) {
        if (auto loader = Loader::GetLoader(EmulationSession::GetInstance().System(), file); loader) {
            auto const file_type = loader->GetFileType();
            if (file_type == Loader::FileType::Unknown || file_type == Loader::FileType::Error) {
                if (is_content_uri) {
                    LOG_WARNING(Loader, "GameMetadata: {} is not a recognised game file (type {})", path,
                                Loader::GetFileTypeString(file_type));
                }
                return false;
            }
            if ((file_type == Loader::FileType::NSP || file_type == Loader::FileType::XCI ||
                 file_type == Loader::FileType::NSZ || file_type == Loader::FileType::XCZ) &&
                !Loader::IsBootableGameContainer(file, file_type)) {
                if (is_content_uri) {
                    LOG_WARNING(Loader, "GameMetadata: {} is a {} container without a bootable program", path,
                                Loader::GetFileTypeString(file_type));
                }
                return false;
            }
            u64 program_id = 0;
            if (loader->ReadProgramId(program_id) != Loader::ResultStatus::Success) {
                if (is_content_uri) {
                    LOG_WARNING(Loader, "GameMetadata: cannot read the program id of {}", path);
                }
                return false;
            }
            return true;
        }
        if (is_content_uri) {
            LOG_WARNING(Loader, "GameMetadata: no loader for {}", path);
        }
        return false;
    }
    if (is_content_uri) {
        LOG_WARNING(Loader, "GameMetadata: cannot open {}", path);
    }
    return false;
}

jstring Java_org_yuzu_yuzu_1emu_utils_GameMetadata_getTitle(JNIEnv* env, jobject obj, jstring jpath) {
    return Common::Android::ToJString(env, GetRomMetadata(Common::Android::GetJString(env, jpath)).title);
}

jstring Java_org_yuzu_yuzu_1emu_utils_GameMetadata_getProgramId(JNIEnv* env, jobject obj, jstring jpath) {
    return Common::Android::ToJString(env, std::to_string(GetRomMetadata(Common::Android::GetJString(env, jpath)).programId));
}

jstring Java_org_yuzu_yuzu_1emu_utils_GameMetadata_getDeveloper(JNIEnv* env, jobject obj, jstring jpath) {
    return Common::Android::ToJString(env, GetRomMetadata(Common::Android::GetJString(env, jpath)).developer);
}

jstring Java_org_yuzu_yuzu_1emu_utils_GameMetadata_getVersion(JNIEnv* env, jobject obj, jstring jpath, jboolean jreload) {
    return Common::Android::ToJString(env, GetRomMetadata(Common::Android::GetJString(env, jpath), jreload).version);
}

jlong Java_org_yuzu_yuzu_1emu_utils_GameMetadata_getTitleVersion(JNIEnv* env, jobject obj, jstring jpath) {
    const std::string path = Common::Android::GetJString(env, jpath);
    if (const auto it = m_rom_metadata_cache.find(path); it != m_rom_metadata_cache.end()) {
        return static_cast<jlong>(it->second.titleVersion);
    }
    return static_cast<jlong>(CacheRomMetadata(path).titleVersion);
}

jbyteArray Java_org_yuzu_yuzu_1emu_utils_GameMetadata_getIcon(JNIEnv* env, jobject obj, jstring jpath) {
    auto icon_data = GetRomMetadata(Common::Android::GetJString(env, jpath)).icon;
    jbyteArray icon = env->NewByteArray(jsize(icon_data.size()));
    env->SetByteArrayRegion(icon, 0, env->GetArrayLength(icon), reinterpret_cast<jbyte*>(icon_data.data()));
    return icon;
}

jbyteArray Java_org_yuzu_yuzu_1emu_utils_GameMetadata_getBanner(JNIEnv* env, jobject obj, jstring jpath) {
    auto banner_data = GetRomMetadata(Common::Android::GetJString(env, jpath)).banner;
    jbyteArray banner = env->NewByteArray(jsize(banner_data.size()));
    env->SetByteArrayRegion(banner, 0, env->GetArrayLength(banner), reinterpret_cast<jbyte*>(banner_data.data()));
    return banner;
}

jbyteArray Java_org_yuzu_yuzu_1emu_utils_GameMetadata_getLogo(JNIEnv* env, jobject obj, jstring jpath) {
    auto logo_data = GetRomMetadata(Common::Android::GetJString(env, jpath)).logo;
    jbyteArray logo = env->NewByteArray(jsize(logo_data.size()));
    env->SetByteArrayRegion(logo, 0, env->GetArrayLength(logo), reinterpret_cast<jbyte*>(logo_data.data()));
    return logo;
}

jboolean Java_org_yuzu_yuzu_1emu_utils_GameMetadata_getIsHomebrew(JNIEnv* env, jobject obj, jstring jpath) {
    return jboolean(GetRomMetadata(Common::Android::GetJString(env, jpath)).isHomebrew);
}

void Java_org_yuzu_yuzu_1emu_utils_GameMetadata_resetMetadata(JNIEnv* env, jobject obj) {
    m_rom_metadata_cache.clear();
}

} // extern "C"
