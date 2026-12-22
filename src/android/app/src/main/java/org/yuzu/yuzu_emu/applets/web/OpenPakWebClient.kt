// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

package org.yuzu.yuzu_emu.applets.web

import android.net.Uri
import android.webkit.WebResourceRequest
import android.webkit.WebResourceResponse
import okhttp3.Cookie
import okhttp3.CookieJar
import okhttp3.Dns
import okhttp3.HttpUrl
import okhttp3.HttpUrl.Companion.toHttpUrlOrNull
import okhttp3.OkHttpClient
import okhttp3.Request
import okhttp3.RequestBody.Companion.toRequestBody
import okhttp3.Response
import org.yuzu.yuzu_emu.utils.Log
import java.io.IOException
import java.net.InetAddress
import java.security.KeyStore
import java.security.MessageDigest
import java.security.SecureRandom
import java.security.cert.CertificateFactory
import java.security.cert.X509Certificate
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.TimeUnit
import javax.net.ssl.SSLContext
import javax.net.ssl.TrustManagerFactory
import javax.net.ssl.X509TrustManager

/**
 * Routes the in-app WebView's http(s) traffic to OpenPak's console server while keeping the
 * ORIGINAL host for SNI, the Host header and hostname verification, and trusting ONLY OpenPak's
 * pinned CA.
 *
 * WebView cannot set SNI, connect to a different address than the URL host, or pin a CA, so every
 * request is forwarded through this OkHttp client from [WebBrowserActivity]'s
 * `shouldInterceptRequest`. A custom [Dns] resolves every host to the console server address while
 * the URL host stays untouched, so OkHttp sets SNI = original host, sends Host = original host, and
 * verifies the peer chain against the OpenPak CA (no system trust store).
 *
 * Redirects are followed manually so a redirect that ends on the OAuth callback (a non-http(s)
 * scheme, or an http(s) URL carrying the `code`) can be captured and reported through
 * [onOAuthCallback].
 */
class OpenPakWebClient(
    private val consoleServer: String,
    private val caPem: String,
    private val onOAuthCallback: (String) -> Unit,
) {
    companion object {
        /** The default console server when the profile/server.json does not name one. */
        private const val DEFAULT_CONSOLE_SERVER = "145.241.199.19"

        /** The pinned CA endpoint and its SHA-256, used only when native hands us no cached PEM. */
        private const val CA_URL = "https://openpak.org/api/v1/network/ca.pem"
        private const val CA_SHA256 = "fb0f96c9ae7576067734b9addaac53a742267fe3ada13b60f2e0645d4d32ff32"

        private const val MAX_REDIRECTS = 20

        private val SKIP_REQUEST_HEADERS = setOf(
            "host", "content-length", "connection", "accept-encoding", "transfer-encoding",
            "cookie", "proxy-connection", "keep-alive", "upgrade",
        )

        private val SKIP_RESPONSE_HEADERS = setOf(
            "set-cookie", "content-length", "content-encoding", "transfer-encoding",
            "connection", "keep-alive",
        )
    }

    private val consoleServerHost: String = consoleServer.ifBlank { DEFAULT_CONSOLE_SERVER }

    private val client: OkHttpClient by lazy { buildClient() }

    private fun buildClient(): OkHttpClient {
        val ca = caPem.ifBlank { fetchPinnedCa() }
        val trustManager = buildTrustManager(ca)
        val sslContext = SSLContext.getInstance("TLS").apply {
            init(null, arrayOf(trustManager), SecureRandom())
        }

        // Every host resolves to the console server; the URL host stays intact so SNI, the Host
        // header and hostname verification all use the original host.
        val dns = object : Dns {
            override fun lookup(hostname: String): List<InetAddress> =
                listOf(InetAddress.getByName(consoleServerHost))
        }

        return OkHttpClient.Builder()
            .dns(dns)
            .sslSocketFactory(sslContext.socketFactory, trustManager)
            // OkHttp's default hostname verifier (OkHostnameVerifier) checks the ORIGINAL request
            // host against the certificate, which is exactly what we want.
            .cookieJar(cookieJar)
            .connectTimeout(30, TimeUnit.SECONDS)
            .readTimeout(60, TimeUnit.SECONDS)
            .writeTimeout(60, TimeUnit.SECONDS)
            // Redirects are followed by hand so the OAuth callback URL can be captured.
            .followRedirects(false)
            .followSslRedirects(false)
            .build()
    }

    /** In-memory cookies scoped to this browser session (the OAuth flow is server-driven). */
    private val cookieJar = object : CookieJar {
        private val cookies = ConcurrentHashMap<String, Cookie>()

        override fun saveFromResponse(url: HttpUrl, cookies: List<Cookie>) {
            for (cookie in cookies) {
                this.cookies["${cookie.name}@${cookie.domain}@${cookie.path}"] = cookie
            }
        }

        override fun loadForRequest(url: HttpUrl): List<Cookie> {
            val now = System.currentTimeMillis()
            return cookies.values.filter { it.expiresAt > now && it.matches(url) }
        }
    }

    /**
     * Forwards one WebView request through the OpenPak-routed client and returns the response for
     * WebView to render. Never returns null for http(s): a failure is returned as a synthetic error
     * response so the WebView cannot fall back to contacting the real host.
     */
    fun intercept(request: WebResourceRequest): WebResourceResponse {
        val url = request.url.toString()
        val scheme = request.url.scheme?.lowercase()
        if (scheme != "http" && scheme != "https") {
            return emptyResponse(204, "No Content")
        }
        val httpUrl = url.toHttpUrlOrNull() ?: return errorResponse("unparseable url")

        return try {
            val response = execute(request, httpUrl)
            if (response == null) {
                // The OAuth callback was captured; the activity is finishing, hand back a blank page.
                emptyResponse(204, "No Content")
            } else {
                response.use { resp ->
                    val code = resp.code
                    val message = resp.message
                    val headers = responseHeaders(resp)
                    val body = resp.body
                    val bytes = body?.bytes()
                    val mediaType = body?.contentType()
                    val mimeType = mediaType?.toString() ?: resp.header("Content-Type") ?: "text/html"
                    val encoding = mediaType?.charset()?.name()
                    val stream = bytes?.inputStream() ?: ByteArray(0).inputStream()
                    WebResourceResponse(mimeType, encoding, code, message, headers, stream)
                }
            }
        } catch (e: Exception) {
            Log.error("[WebBrowser] request to $url failed: ${e.message}")
            errorResponse(e.message ?: "request failed")
        }
    }

    /**
     * Executes [request], following http(s) redirects by hand. Returns null once a redirect lands
     * on the OAuth callback (reported through [onOAuthCallback]); otherwise returns the final
     * response.
     */
    private fun execute(request: WebResourceRequest, initialUrl: HttpUrl): Response? {
        var current = Request.Builder()
            .url(initialUrl)
            .apply {
                for ((name, value) in request.requestHeaders.orEmpty()) {
                    if (name.lowercase() in SKIP_REQUEST_HEADERS) continue
                    header(name, value)
                }
                val method = request.method ?: "GET"
                if (method == "GET" || method == "HEAD") {
                    method(method, null)
                } else {
                    // WebResourceRequest does not expose the request body; forward method + headers
                    // with an empty body (a GET-only OAuth flow works end to end).
                    method(method, ByteArray(0).toRequestBody(null))
                }
            }
            .build()

        var redirects = 0
        while (redirects <= MAX_REDIRECTS) {
            val response = client.newCall(current).execute()
            val location = response.header("Location")
            if (response.code in 300..399 && location != null) {
                val callback = oauthCallbackUrl(location, current.url)
                response.close()
                if (callback != null) {
                    onOAuthCallback(callback)
                    return null
                }
                val resolved = current.url.resolve(location)
                if (resolved != null) {
                    // Browsers turn a POST into a GET on 301/302.
                    val wasPost = current.method == "POST"
                    current = current.newBuilder().url(resolved).apply {
                        if ((response.code == 301 || response.code == 302) && wasPost) {
                            method("GET", null)
                        }
                    }.build()
                    redirects++
                    continue
                }
            }
            return response
        }
        Log.warning("[WebBrowser] too many redirects for ${initialUrl}")
        return null
    }

    /**
     * Returns the URL to hand back as the OAuth result when a redirect lands on the callback, else
     * null. A callback is a non-http(s) scheme (the game's custom `redirect_uri`), or an http(s)
     * URL that carries the OAuth `code`/token.
     */
    private fun oauthCallbackUrl(location: String, base: HttpUrl): String? {
        val resolved = base.resolve(location)?.toString() ?: location
        return if (isOAuthCallback(resolved)) resolved else null
    }

    private fun responseHeaders(response: Response): Map<String, String> {
        val result = mutableMapOf<String, String>()
        for ((name, value) in response.headers) {
            if (name.lowercase() in SKIP_RESPONSE_HEADERS) continue
            result[name] = value
        }
        return result
    }

    private fun buildTrustManager(caPem: String): X509TrustManager {
        if (caPem.isBlank()) {
            throw IllegalStateException("no OpenPak CA available")
        }
        val certificates = CertificateFactory.getInstance("X.509")
            .generateCertificates(caPem.byteInputStream())
            .filterIsInstance<X509Certificate>()
        if (certificates.isEmpty()) {
            throw IllegalStateException("OpenPak CA file held no certificate")
        }
        val keyStore = KeyStore.getInstance(KeyStore.getDefaultType()).apply {
            load(null, null)
            certificates.forEachIndexed { index, cert -> setCertificateEntry("openpak-ca-$index", cert) }
        }
        val tmf = TrustManagerFactory.getInstance(TrustManagerFactory.getDefaultAlgorithm()).apply {
            init(keyStore)
        }
        return tmf.trustManagers.filterIsInstance<X509TrustManager>().first()
    }

    /** Fetches the pinned CA once, over the public web (openpak.org), and checks its SHA-256 pin. */
    private fun fetchPinnedCa(): String {
        return try {
            val plain = OkHttpClient.Builder()
                .connectTimeout(15, TimeUnit.SECONDS)
                .readTimeout(15, TimeUnit.SECONDS)
                .build()
            val request = Request.Builder().url(CA_URL).build()
            plain.newCall(request).execute().use { response ->
                if (!response.isSuccessful) throw IOException("HTTP ${response.code}")
                val body = response.body?.string() ?: throw IOException("empty body")
                val sha = MessageDigest.getInstance("SHA-256")
                    .digest(body.toByteArray(Charsets.UTF_8))
                    .joinToString("") { "%02x".format(it) }
                if (!sha.equals(CA_SHA256, ignoreCase = true)) {
                    throw IOException("CA SHA-256 mismatch: $sha")
                }
                body
            }
        } catch (e: Exception) {
            Log.error("[WebBrowser] could not fetch the pinned OpenPak CA: ${e.message}")
            throw IllegalStateException("could not fetch the pinned OpenPak CA", e)
        }
    }

    private fun emptyResponse(code: Int, message: String): WebResourceResponse {
        return WebResourceResponse("text/plain", "UTF-8", code, message, emptyMap(), ByteArray(0).inputStream())
    }

    private fun errorResponse(detail: String): WebResourceResponse {
        val body = "OpenPak web request failed: $detail".toByteArray(Charsets.UTF_8)
        return WebResourceResponse("text/plain", "UTF-8", 502, "Bad Gateway", emptyMap(), body.inputStream())
    }
}

/**
 * Whether [url] is the end of the Microsoft/Xbox OAuth flow: a non-http(s) scheme (the game's
 * custom `redirect_uri` such as `ms-xal-…` or `minecraft://…`), or an http(s) URL carrying the
 * `code`/token. Well-known browser schemes are deliberately not treated as callbacks.
 */
internal fun isOAuthCallback(url: String): Boolean {
    val uri = Uri.parse(url) ?: return false
    val scheme = uri.scheme?.lowercase() ?: return false
    if (scheme != "http" && scheme != "https") {
        return scheme !in setOf(
            "javascript", "about", "data", "blob", "file", "content", "mailto", "tel", "intent",
        )
    }
    val query = uri.query ?: ""
    val fragment = uri.fragment ?: ""
    return query.contains("code=") || fragment.contains("code=") ||
        query.contains("access_token=") || fragment.contains("access_token=") ||
        query.contains("id_token=") || fragment.contains("id_token=")
}
