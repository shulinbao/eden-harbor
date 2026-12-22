// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

package org.yuzu.yuzu_emu.applets.web

import android.content.Context
import android.content.Intent
import android.net.http.SslError
import android.os.Bundle
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.webkit.CookieManager
import android.webkit.SslErrorHandler
import android.webkit.WebChromeClient
import android.webkit.WebResourceRequest
import android.webkit.WebResourceResponse
import android.webkit.WebSettings
import android.webkit.WebView
import android.webkit.WebViewClient
import android.widget.Button
import android.widget.FrameLayout
import android.widget.ProgressBar
import androidx.appcompat.app.AppCompatActivity
import org.yuzu.yuzu_emu.NativeLibrary
import org.yuzu.yuzu_emu.utils.Log

/**
 * The in-app Web browser for the Web applet. It loads the game's OAuth URL through [OpenPakWebClient]
 * (so the traffic reaches OpenPak's console server with the original SNI + Host and only OpenPak's
 * CA), captures the final OAuth redirect, and delivers that URL back to [WebBrowser.openExternal].
 */
class WebBrowserActivity : AppCompatActivity() {

    private var webView: WebView? = null
    private var startUrl: String = ""
    private var finished = false

    private val webClient: OpenPakWebClient by lazy {
        OpenPakWebClient(
            consoleServer = NativeLibrary.openPakConsoleServer(),
            caPem = NativeLibrary.openPakCaPem(),
        ) { url -> runOnUiThread { finishWith(url) } }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        startUrl = intent.getStringExtra(EXTRA_URL).orEmpty()
        if (startUrl.isEmpty()) {
            finishWith("")
            return
        }
        buildUi()
    }

    private fun buildUi() {
        val web = WebView(this)
        web.layoutParams = FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT,
            ViewGroup.LayoutParams.MATCH_PARENT,
        )
        web.setBackgroundColor(android.graphics.Color.WHITE)

        val progress = ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal).apply {
            isIndeterminate = false
            max = 100
            visibility = View.GONE
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                dp(3),
                Gravity.TOP,
            )
        }

        val cancel = Button(this).apply {
            text = "Cancel"
            setOnClickListener { finishWith(startUrl) }
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
                Gravity.TOP or Gravity.END,
            ).apply {
                topMargin = dp(12)
                marginEnd = dp(12)
            }
        }

        val root = FrameLayout(this)
        root.addView(web)
        root.addView(progress)
        root.addView(cancel)
        setContentView(root)

        webView = web
        web.settings.apply {
            javaScriptEnabled = true
            domStorageEnabled = true
            javaScriptCanOpenWindowsAutomatically = true
            setSupportMultipleWindows(false)
            cacheMode = WebSettings.LOAD_DEFAULT
            mediaPlaybackRequiresUserGesture = false
        }
        CookieManager.getInstance().setAcceptCookie(true)
        CookieManager.getInstance().setAcceptThirdPartyCookies(web, true)

        web.webChromeClient = object : WebChromeClient() {
            override fun onProgressChanged(view: WebView, newProgress: Int) {
                progress.progress = newProgress
                progress.visibility = if (newProgress >= 100) View.GONE else View.VISIBLE
            }
        }

        web.webViewClient = object : WebViewClient() {
            override fun shouldOverrideUrlLoading(view: WebView, request: WebResourceRequest): Boolean {
                val url = request.url.toString()
                if (isOAuthCallback(url)) {
                    finishWith(url)
                    return true
                }
                return false
            }

            override fun shouldInterceptRequest(
                view: WebView,
                request: WebResourceRequest,
            ): WebResourceResponse {
                return webClient.intercept(request)
            }

            override fun onPageFinished(view: WebView, url: String) {
                // Belt and suspenders: the OAuth callback is normally caught earlier, but check the
                // loaded URL too.
                if (isOAuthCallback(url)) {
                    finishWith(url)
                }
            }

            override fun onReceivedSslError(
                view: WebView,
                handler: SslErrorHandler,
                error: SslError,
            ) {
                // The WebView should never do its own TLS (shouldInterceptRequest routes everything),
                // and we never trust the system store; fail closed.
                Log.warning("[WebBrowser] unexpected WebView SSL error: ${error.primaryError}")
                handler.cancel()
            }
        }

        web.loadUrl(startUrl)
    }

    private fun finishWith(url: String) {
        if (finished) return
        finished = true
        deliver(url)
        finish()
    }

    // Catch every way the activity can close (system back, back gesture on API 33+, the Cancel
    // button) and return the original URL as a WindowClosed/cancelled result.
    override fun finish() {
        if (!finished) {
            finishWith(startUrl)
            return
        }
        super.finish()
    }

    override fun onDestroy() {
        webView?.destroy()
        webView = null
        super.onDestroy()
    }

    private fun dp(value: Int): Int = (value * resources.displayMetrics.density).toInt()

    companion object {
        private const val EXTRA_URL = "openpak.web.url"

        @Volatile
        private var pendingResult: ((String?) -> Unit)? = null

        /** Starts the activity; [onResult] is invoked once, with the final URL (or null). */
        fun launch(context: Context, url: String, onResult: (String?) -> Unit) {
            pendingResult = onResult
            context.startActivity(Intent(context, WebBrowserActivity::class.java).putExtra(EXTRA_URL, url))
        }

        private fun deliver(url: String?) {
            val callback = pendingResult
            pendingResult = null
            callback?.invoke(url)
        }
    }
}
