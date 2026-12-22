// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "common/android/android_common.h"
#include "common/android/id_cache.h"
#include "jni/applets/web_browser.h"
#include "common/logging.h"

static jclass s_native_library_class = nullptr;
static jmethodID s_open_external_url = nullptr;

namespace Common::Android::WebBrowser {

void InitJNI(JNIEnv* env) {
    const jclass local = env->FindClass("org/yuzu/yuzu_emu/NativeLibrary");
    s_native_library_class = static_cast<jclass>(env->NewGlobalRef(local));
    env->DeleteLocalRef(local);
    s_open_external_url = env->GetStaticMethodID(s_native_library_class, "openExternalUrl", "(Ljava/lang/String;)Ljava/lang/String;");
}

void CleanupJNI(JNIEnv* env) {
    if (s_native_library_class != nullptr) {
        env->DeleteGlobalRef(s_native_library_class);
        s_native_library_class = nullptr;
    }
    s_open_external_url = nullptr;
}

void AndroidWebBrowser::OpenLocalWebPage(const std::string& local_url, ExtractROMFSCallback extract_romfs_callback, OpenWebPageCallback callback) const {
    LOG_WARNING(Frontend, "(STUBBED)");
    callback(Service::AM::Frontend::WebExitReason::WindowClosed, "");
}

void AndroidWebBrowser::OpenExternalWebPage(const std::string& external_url, OpenWebPageCallback callback) const {
    // The in-app WebView runs the OAuth flow and blocks until it finishes, returning the final URL
    // (which carries the OAuth code). Run the JNI call on a dedicated thread: calling from this
    // thread (the CPU fiber) crashes it, and JNI must never run on the fiber.
    const std::string final_url = Common::Android::RunJNIOnFiber<std::string>([&](JNIEnv* env) {
        if (env == nullptr || s_native_library_class == nullptr || s_open_external_url == nullptr) {
            LOG_ERROR(Frontend, "JNI not initialized, cannot open {}", external_url);
            return external_url;
        }
        const jstring j_url = Common::Android::ToJString(env, external_url);
        const jobject j_result =
            env->CallStaticObjectMethod(s_native_library_class, s_open_external_url, j_url);
        env->DeleteLocalRef(j_url);
        if (j_result == nullptr) {
            return external_url;
        }
        const std::string result =
            Common::Android::GetJString(env, static_cast<jstring>(j_result));
        env->DeleteLocalRef(j_result);
        return result;
    });

    // A different, non-empty URL means the WebView captured the OAuth callback; otherwise the user
    // cancelled (or it timed out) and the original URL is returned unchanged.
    if (final_url.empty() || final_url == external_url) {
        callback(Service::AM::Frontend::WebExitReason::WindowClosed, external_url);
    } else {
        callback(Service::AM::Frontend::WebExitReason::CallbackURL, final_url);
    }
}

} // namespace Common::Android::WebBrowser
