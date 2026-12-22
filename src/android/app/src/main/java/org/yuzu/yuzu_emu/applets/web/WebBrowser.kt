// SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

package org.yuzu.yuzu_emu.applets.web

import androidx.annotation.Keep
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicReference
import org.yuzu.yuzu_emu.NativeLibrary
import org.yuzu.yuzu_emu.utils.Log

/**
    Runs the Web applet in an in-app WebView and blocks until it finishes, returning the final URL
    (the OAuth callback URL on success, or the original URL on cancel/timeout).
*/

@Keep
object WebBrowser {
    private const val TIMEOUT_MINUTES = 5L

    @JvmStatic
    fun openExternal(url: String): String {
        val activity = NativeLibrary.sEmulationActivity.get()
        if (activity == null) {
            Log.warning("[WebBrowser] no emulation activity; cannot open $url")
            return url
        }

        val latch = CountDownLatch(1)
        val result = AtomicReference(url)

        activity.runOnUiThread {
            try {
                WebBrowserActivity.launch(activity, url) { finalUrl ->
                    if (!finalUrl.isNullOrBlank()) {
                        result.set(finalUrl)
                    }
                    latch.countDown()
                }
            } catch (e: Exception) {
                Log.error("[WebBrowser] failed to launch $url: ${e.message}")
                latch.countDown()
            }
        }

        try {
            latch.await(TIMEOUT_MINUTES, TimeUnit.MINUTES)
        } catch (e: InterruptedException) {
            Thread.currentThread().interrupt()
            Log.warning("[WebBrowser] interrupted while waiting for $url")
        }

        return result.get()
    }
}
