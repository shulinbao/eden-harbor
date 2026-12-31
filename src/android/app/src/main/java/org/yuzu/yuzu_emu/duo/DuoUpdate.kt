// SPDX-FileCopyrightText: Copyright 2026 shulinbao
// SPDX-License-Identifier: GPL-3.0-or-later

package org.yuzu.yuzu_emu.duo

import android.content.pm.PackageInstaller
import com.fasterxml.jackson.module.kotlin.jacksonObjectMapper
import java.math.BigInteger

/**
 * Eden Harbor: the pure part of the in-app update (DuoUpdater does the network, prompt and
 * install). Eden Harbor's own releases are read from GitHub; upstream's update checker stays off
 * (duo.gradle) because it reads upstream Eden's feed.
 *
 * Release tags look like "v0.5-alpha" (name "Eden Harbor 0.5 alpha") and carry one APK named
 * app-mainline-release.apk; the installed versionName is "0.5 alpha" (duo.gradle), which
 * [compare] parses as the same version as the tag.
 */
object DuoUpdate {
    const val REPOSITORY = "shulinbao/eden-harbor"
    const val LATEST_URL = "https://api.github.com/repos/$REPOSITORY/releases/latest"
    const val RELEASES_URL = "https://github.com/$REPOSITORY/releases"
    private const val DOWNLOAD_PREFIX = "https://github.com/$REPOSITORY/releases/download/"

    /** The one APK a release ships; the asset name is the same in every Eden Harbor release. */
    const val ASSET_NAME = "app-mainline-release.apk"

    /** The longest release notes the prompt shows; longer notes are cut at a word. */
    const val NOTES_MAX_CHARS = 700

    data class Release(
        /** The release version without the tag's "v", e.g. "0.5-alpha" (tag "v0.5-alpha"). */
        val version: String,
        val tag: String,
        val notes: String,
        val pageUrl: String,
        val assetName: String,
        val downloadUrl: String,
        val size: Long,
        /** The asset's SHA-256 from GitHub's digest field, lower case; null when not given. */
        val sha256: String?
    )

    private val mapper = jacksonObjectMapper()

    // Up to four numeric parts, then an optional SemVer pre-release (Eden Harbor's tags carry
    // its channel: "v0.5-alpha" -> 0.5-alpha) and build metadata ("+...").
    private val versionPattern =
        Regex("""^[vV]?(\d+(?:\.\d+){0,3})(?:-([0-9A-Za-z.-]+))?(?:\+[0-9A-Za-z.-]+)?$""")

    // Build-type suffixes upstream's build.gradle.kts appends to versionName; they say how a
    // build was made, not that it is older than the release of the same version.
    private val buildTypeSuffix = Regex("""-(relWithDebInfo|debug)$""", RegexOption.IGNORE_CASE)

    // The installed versionName has a spaced channel name ("0.5 alpha", duo.gradle); it is the
    // same version as the release tag's pre-release identifier ("v0.5-alpha" -> "0.5-alpha").
    private val spacedChannel = Regex("""\s+(?=[0-9A-Za-z])""")

    private val assetPattern = Regex("""^app-mainline-release\.apk$""")

    /**
     * Orders two Eden Harbor versions: negative when [left] is older, 0 when equal, positive when
     * newer; null when either is not a version (an unknown build is never offered anything).
     * Missing numeric parts count as 0 ("0.5" == "0.5.0"); a pre-release is older than the
     * release of the same version and pre-releases compare by SemVer identifiers, so
     * "v0.5-alpha" == "0.5 alpha" and "0.4 alpha" < "0.5 alpha".
     */
    fun compare(left: String, right: String): Int? {
        val a = parse(left) ?: return null
        val b = parse(right) ?: return null
        val an = a.groupValues[1].split('.').map(::BigInteger)
        val bn = b.groupValues[1].split('.').map(::BigInteger)
        for (i in 0 until maxOf(an.size, bn.size)) {
            val difference = an.getOrElse(i) { BigInteger.ZERO }
                .compareTo(bn.getOrElse(i) { BigInteger.ZERO })
            if (difference != 0) return difference
        }
        return comparePreRelease(a.groupValues[2], b.groupValues[2])
    }

    private fun parse(version: String): MatchResult? =
        versionPattern.matchEntire(
            version.trim().replace(buildTypeSuffix, "").replace(spacedChannel, "-")
        )

    private fun comparePreRelease(left: String, right: String): Int {
        if (left == right) return 0
        if (left.isEmpty()) return 1
        if (right.isEmpty()) return -1
        val a = left.split('.')
        val b = right.split('.')
        for (i in 0 until minOf(a.size, b.size)) {
            val an = a[i].toBigIntegerOrNull()
            val bn = b[i].toBigIntegerOrNull()
            val difference = when {
                an != null && bn != null -> an.compareTo(bn)
                an != null -> -1
                bn != null -> 1
                else -> a[i].compareTo(b[i])
            }
            if (difference != 0) return difference
        }
        return a.size.compareTo(b.size)
    }

    /** Whether [latest] is newer than the installed [current] version. */
    fun isNewer(latest: String, current: String): Boolean = (compare(latest, current) ?: 0) > 0

    /**
     * Whether to offer [release] to a user on [current]: it must be newer, and the automatic
     * check also leaves out the version the user chose to skip ([skipped]).
     */
    fun shouldOffer(release: Release?, current: String, skipped: String?): Boolean =
        release != null && isNewer(release.version, current) &&
            (skipped == null || compare(release.version, skipped) != 0)

    /**
     * The release in GitHub's releases/latest answer ([json]), or null when it is a draft or a
     * pre-release, its tag is not a version, or it has no Eden Harbor APK from this repository.
     */
    fun parseLatest(json: String): Release? {
        val release = runCatching { mapper.readTree(json) }.getOrNull() ?: return null
        if (!release.isObject) return null
        if (release.path("draft").asBoolean() || release.path("prerelease").asBoolean()) {
            return null
        }
        val tag = release.path("tag_name").asText("")
        if (versionPattern.matchEntire(tag) == null) return null
        val version = tag.removePrefix("v").removePrefix("V")
        val assets = release.path("assets").filter { asset ->
            assetPattern.matches(asset.path("name").asText("")) &&
                asset.path("browser_download_url").asText("").startsWith(DOWNLOAD_PREFIX)
        }
        // Prefer the release APK by name should a release ever carry more than one asset.
        val asset = assets.firstOrNull { it.path("name").asText() == ASSET_NAME }
            ?: assets.firstOrNull() ?: return null
        val digest = asset.path("digest").asText("")
        val sha256 = digest.removePrefix("sha256:").lowercase()
            .takeIf { digest.startsWith("sha256:") && it.matches(Regex("[0-9a-f]{64}")) }
        return Release(
            version = version,
            tag = tag,
            notes = release.path("body").asText(""),
            pageUrl = release.path("html_url").asText("")
                .takeIf { it.startsWith("https://github.com/$REPOSITORY/") }
                ?: "$RELEASES_URL/tag/$tag",
            assetName = asset.path("name").asText(),
            downloadUrl = asset.path("browser_download_url").asText(),
            size = asset.path("size").asLong(0),
            sha256 = sha256
        )
    }

    /** What a PackageInstaller session status means for the user (DuoInstallReceiver). */
    enum class InstallOutcome {
        SUCCESS,
        NEEDS_CONFIRMATION,
        CANCELLED,
        DOWNGRADE,
        CONFLICT,
        INVALID,
        INCOMPATIBLE,
        STORAGE,
        BLOCKED,
        FAILED
    }

    /**
     * Maps PackageInstaller.EXTRA_STATUS (and EXTRA_STATUS_MESSAGE) to an [InstallOutcome]. A
     * lower versionCode fails with the message "INSTALL_FAILED_VERSION_DOWNGRADE"; the status
     * that carries it varies by device (STATUS_FAILURE_INCOMPATIBLE on stock Android,
     * STATUS_FAILURE_INVALID on the AYN Thor), so the message is checked first for every failure.
     */
    fun installOutcome(status: Int, message: String?): InstallOutcome = when {
        status == PackageInstaller.STATUS_SUCCESS -> InstallOutcome.SUCCESS
        status == PackageInstaller.STATUS_PENDING_USER_ACTION -> InstallOutcome.NEEDS_CONFIRMATION
        message?.contains("VERSION_DOWNGRADE") == true -> InstallOutcome.DOWNGRADE
        else -> when (status) {
            PackageInstaller.STATUS_FAILURE_ABORTED -> InstallOutcome.CANCELLED
            PackageInstaller.STATUS_FAILURE_CONFLICT -> InstallOutcome.CONFLICT
            PackageInstaller.STATUS_FAILURE_INVALID -> InstallOutcome.INVALID
            PackageInstaller.STATUS_FAILURE_STORAGE -> InstallOutcome.STORAGE
            PackageInstaller.STATUS_FAILURE_BLOCKED -> InstallOutcome.BLOCKED
            PackageInstaller.STATUS_FAILURE_INCOMPATIBLE -> InstallOutcome.INCOMPATIBLE
            else -> InstallOutcome.FAILED
        }
    }

    /**
     * Release notes (GitHub Markdown) as plain text for the prompt: links keep their text,
     * emphasis, heading and code marks go, list dashes become bullets, and the text is cut to
     * [maxChars] at a word boundary.
     */
    fun plainNotes(markdown: String, maxChars: Int = NOTES_MAX_CHARS): String {
        val text = markdown.replace("\r\n", "\n")
            .replace(Regex("""!\[([^\]]*)]\([^)]*\)"""), "$1")
            .replace(Regex("""\[([^\]]+)]\([^)]*\)"""), "$1")
            .replace(Regex("""(?m)^#{1,6}[ \t]*"""), "")
            .replace(Regex("""(?m)^[ \t]*[-*][ \t]+"""), "• ")
            .replace(Regex("""\*\*|__|`"""), "")
            .replace(Regex("""\n{3,}"""), "\n\n")
            .trim()
        if (text.length <= maxChars) return text
        val cut = text.substring(0, maxChars)
        val end = cut.lastIndexOfAny(charArrayOf(' ', '\n')).takeIf { it > maxChars / 2 }
            ?: maxChars
        return cut.substring(0, end).trimEnd() + "…"
    }
}
