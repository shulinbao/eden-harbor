// SPDX-FileCopyrightText: Copyright 2026 shulinbao
// SPDX-License-Identifier: GPL-3.0-or-later

package org.yuzu.yuzu_emu.duo

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import org.yuzu.yuzu_emu.duo.DuoUpdate.InstallOutcome

class DuoUpdateTest {
    private val sha = "e356526f90546ede25b7893bc8d69ac488388aa64ed8005550768a04f200b56e"

    /** GitHub's releases/latest answer for v0.5-alpha, trimmed to the fields that matter. */
    private fun latestJson(
        tag: String = "v0.5-alpha",
        prerelease: Boolean = false,
        draft: Boolean = false,
        assets: String = asset("app-mainline-release.apk", tag)
    ) = """
        {
          "html_url": "https://github.com/shulinbao/eden-harbor/releases/tag/$tag",
          "tag_name": "$tag",
          "name": "Eden Harbor ${tag.removePrefix("v").replace("-", " ")}",
          "draft": $draft,
          "prerelease": $prerelease,
          "published_at": "2026-12-30T12:13:28Z",
          "assets": [$assets],
          "body": "Eden Harbor 0.5 alpha: friend invitations work end to end.\r\n\r\nUpdate: install over your current Eden Harbor.\r\n\r\n- **Companions**: https://github.com/shulinbao/eden-duo-companions"
        }
    """.trimIndent()

    private fun asset(
        name: String,
        tag: String = "v0.5-alpha",
        repo: String = "shulinbao/eden-harbor"
    ) =
        """
        {
          "name": "$name",
          "content_type": "application/vnd.android.package-archive",
          "size": 23918410,
          "digest": "sha256:$sha",
          "browser_download_url": "https://github.com/$repo/releases/download/$tag/$name"
        }
        """.trimIndent()

    @Test
    fun ordersReleaseVersions() {
        assertTrue(DuoUpdate.compare("1.3.5", "1.3.4")!! > 0)
        assertTrue(DuoUpdate.compare("1.3.4", "1.3.5")!! < 0)
        assertTrue(DuoUpdate.compare("1.10.0", "1.9.9")!! > 0)
        assertTrue(DuoUpdate.compare("2.0", "1.99.99")!! > 0)
        assertEquals(0, DuoUpdate.compare("0.4 alpha", "0.4-alpha"))
        assertTrue(DuoUpdate.compare("0.4.0", "0.4 alpha")!! > 0)
        assertEquals(0, DuoUpdate.compare("1.3.4", "1.3.4"))
        assertEquals(0, DuoUpdate.compare("v1.3.4", "1.3.4"))
        assertEquals(0, DuoUpdate.compare("1.3.4", "1.3.4.0"))
    }

    @Test
    fun edenHarborTagsCompareToInstalledVersionNames() {
        // The release tag is v0.5-alpha; duo.gradle's versionName is "0.5 alpha".
        assertEquals(0, DuoUpdate.compare("v0.5-alpha", "0.5 alpha"))
        assertEquals(0, DuoUpdate.compare("0.5-alpha", "0.5 alpha"))
        assertTrue(DuoUpdate.isNewer("v0.6-alpha", "0.5 alpha"))
        assertTrue(DuoUpdate.isNewer("v0.5-alpha", "0.4 alpha"))
        assertFalse(DuoUpdate.isNewer("v0.4-alpha", "0.5 alpha"))
        assertFalse(DuoUpdate.isNewer("v0.5-alpha", "0.5 alpha"))
        assertFalse(DuoUpdate.isNewer("v0.5-alpha", "0.5 alpha-relWithDebInfo"))
        assertTrue(DuoUpdate.isNewer("v0.5-beta", "0.5 alpha"))
        assertTrue(DuoUpdate.isNewer("v0.6-alpha", "0.5 alpha-relWithDebInfo"))
        assertFalse(DuoUpdate.isNewer("v0.5-alpha", "0.6 alpha"))
        // "No release yet" is never newer than the installed version.
        assertFalse(DuoUpdate.isNewer("v0.4-alpha", "0.5 alpha-debug"))
    }

    @Test
    fun ordersFourPartHotfixes() {
        assertTrue(DuoUpdate.compare("1.3.2.2", "1.3.3")!! < 0)
        assertTrue(DuoUpdate.compare("1.3.2.2", "1.3.2.1")!! > 0)
        assertTrue(DuoUpdate.compare("1.3.2.2", "1.3.2")!! > 0)
        assertTrue(DuoUpdate.isNewer("v1.3.3", "1.3.2.2"))
        assertFalse(DuoUpdate.isNewer("v1.3.2.2", "1.3.3"))
    }

    @Test
    fun preReleaseIsOlderThanItsRelease() {
        // A 1.3.5-beta.1 user is offered 1.3.5, but not 1.3.4.
        assertTrue(DuoUpdate.isNewer("1.3.5", "1.3.5-beta.1"))
        assertFalse(DuoUpdate.isNewer("1.3.4", "1.3.5-beta.1"))
        assertTrue(DuoUpdate.compare("1.3.5-beta.2", "1.3.5-beta.1")!! > 0)
        assertTrue(DuoUpdate.compare("1.3.5-beta.10", "1.3.5-beta.2")!! > 0)
        assertTrue(DuoUpdate.compare("1.3.5-rc.1", "1.3.5-beta.9")!! > 0)
        assertTrue(DuoUpdate.compare("1.3.5-beta.1", "1.3.5-test.1")!! < 0)
        assertTrue(DuoUpdate.compare("1.3.5-beta", "1.3.5-beta.1")!! < 0)
        assertEquals(0, DuoUpdate.compare("1.3.5+abc", "1.3.5+def"))
    }

    @Test
    fun buildTypeSuffixesAreNotPreReleases() {
        // Dev builds append upstream's build type to versionName.
        assertEquals(0, DuoUpdate.compare("1.3.5-relWithDebInfo", "1.3.5"))
        assertEquals(0, DuoUpdate.compare("1.3.5-debug", "1.3.5"))
        assertEquals(0, DuoUpdate.compare("1.3.5-beta.2-relWithDebInfo", "1.3.5-beta.2"))
        assertTrue(DuoUpdate.isNewer("1.3.5", "1.3.5-beta.2-debug"))
        assertFalse(DuoUpdate.isNewer("1.3.5", "1.3.5-relWithDebInfo"))
        // Other dev/test suffixes are pre-releases of that version.
        assertTrue(DuoUpdate.isNewer("1.3.5", "1.3.5-test.1"))
        assertTrue(DuoUpdate.isNewer("1.3.5", "1.3.5-dev"))
        assertFalse(DuoUpdate.isNewer("1.3.4", "1.3.5-dev"))
    }

    @Test
    fun unknownVersionsAreNeverOffered() {
        assertNull(DuoUpdate.compare("nightly", "1.3.4"))
        assertNull(DuoUpdate.compare("1.3.4", "e58e17dc69-duo-1.3.5"))
        assertNull(DuoUpdate.compare("1.2.3.4.5", "1.0.0"))
        assertNull(DuoUpdate.compare("", "1.0.0"))
        assertFalse(DuoUpdate.isNewer("1.3.5", "nightly"))
        assertFalse(DuoUpdate.isNewer("garbage", "1.3.4"))
    }

    @Test
    fun parsesTheLatestEdenHarborRelease() {
        val release = DuoUpdate.parseLatest(latestJson())
        assertNotNull(release)
        release!!
        assertEquals("0.5-alpha", release.version)
        assertEquals("v0.5-alpha", release.tag)
        assertEquals("app-mainline-release.apk", release.assetName)
        assertEquals(
            "https://github.com/shulinbao/eden-harbor/releases/download/v0.5-alpha/app-mainline-release.apk",
            release.downloadUrl
        )
        assertEquals(23918410L, release.size)
        assertEquals(sha, release.sha256)
        assertEquals(
            "https://github.com/shulinbao/eden-harbor/releases/tag/v0.5-alpha",
            release.pageUrl
        )
        assertTrue(release.notes.startsWith("Eden Harbor 0.5 alpha"))
        assertEquals("shulinbao/eden-harbor", DuoUpdate.REPOSITORY)
        assertEquals(
            "https://api.github.com/repos/shulinbao/eden-harbor/releases/latest",
            DuoUpdate.LATEST_URL
        )
        assertEquals(
            "https://github.com/shulinbao/eden-harbor/releases",
            DuoUpdate.RELEASES_URL
        )
    }

    @Test
    fun picksTheReleaseApkAndRejectsOtherAssets() {
        // A release may carry a dev asset too (v0.1 had app-mainline-relWithDebInfo.apk).
        val assets = listOf(
            asset("app-mainline-relWithDebInfo.apk"),
            asset("app-mainline-release.apk")
        ).joinToString(",")
        val release = DuoUpdate.parseLatest(latestJson(assets = assets))!!
        assertEquals("0.5-alpha", release.version)
        assertEquals("app-mainline-release.apk", release.assetName)
        // Only the release APK is an update; the old Eden Duo asset names are not.
        assertNull(DuoUpdate.parseLatest(latestJson(assets = asset("app-mainline-relWithDebInfo.apk"))))
        assertNull(DuoUpdate.parseLatest(latestJson(assets = asset("EdenDuo-0.5-alpha.apk"))))
    }

    @Test
    fun rejectsReleasesThatCannotBeInstalled() {
        assertNull(DuoUpdate.parseLatest(latestJson(prerelease = true)))
        assertNull(DuoUpdate.parseLatest(latestJson(draft = true)))
        assertNull(DuoUpdate.parseLatest(latestJson(tag = "nightly-2026")))
        assertNull(DuoUpdate.parseLatest(latestJson(assets = "")))
        assertNull(DuoUpdate.parseLatest(latestJson(assets = asset("Eden-0.5-alpha.apk"))))
        // An APK served from another repository is not Eden Harbor's.
        assertNull(
            DuoUpdate.parseLatest(
                latestJson(assets = asset("app-mainline-release.apk", repo = "someone/else"))
            )
        )
        // A release from the old Eden Duo repository is not an Eden Harbor update either.
        assertNull(
            DuoUpdate.parseLatest(
                latestJson(assets = asset("app-mainline-release.apk", repo = "shulinbao/eden-duo"))
            )
        )
        assertNull(DuoUpdate.parseLatest("""{"message": "API rate limit exceeded"}"""))
        assertNull(DuoUpdate.parseLatest("[]"))
        assertNull(DuoUpdate.parseLatest("not json"))
        assertNull(DuoUpdate.parseLatest(""))
    }

    @Test
    fun missingDigestStillParses() {
        val noDigest = asset("app-mainline-release.apk")
            .replace(Regex(""""digest": "[^"]*",\s*"""), "")
        val release = DuoUpdate.parseLatest(latestJson(assets = noDigest))!!
        assertNull(release.sha256)
    }

    @Test
    fun offersOnlyNewerUnskippedReleases() {
        val r050 = DuoUpdate.parseLatest(latestJson())!!
        val r060 = DuoUpdate.parseLatest(
            latestJson(tag = "v0.6-alpha", assets = asset("app-mainline-release.apk", "v0.6-alpha"))
        )!!
        // Installed 0.5 alpha while v0.5-alpha is the latest release: nothing to offer.
        assertFalse(DuoUpdate.shouldOffer(r050, "0.5 alpha", null))
        assertTrue(DuoUpdate.shouldOffer(r050, "0.4 alpha", null))
        assertTrue(DuoUpdate.shouldOffer(r060, "0.5 alpha", null))
        assertTrue(DuoUpdate.shouldOffer(r060, "0.5 alpha-relWithDebInfo", null))
        // A version the user skipped is not offered again automatically.
        assertFalse(DuoUpdate.shouldOffer(r060, "0.5 alpha", "0.6-alpha"))
        assertFalse(DuoUpdate.shouldOffer(r060, "0.5 alpha", "0.6 alpha"))
        assertTrue(DuoUpdate.shouldOffer(r060, "0.5 alpha", "0.5-alpha"))
        assertTrue(DuoUpdate.shouldOffer(r060, "0.5 alpha", "0.4 alpha"))
        assertFalse(DuoUpdate.shouldOffer(null, "0.5 alpha", null))
    }

    @Test
    fun releaseNotesBecomePlainText() {
        val notes = DuoUpdate.plainNotes(DuoUpdate.parseLatest(latestJson())!!.notes)
        assertEquals(
            "Eden Harbor 0.5 alpha: friend invitations work end to end.\n\n" +
                "Update: install over your current Eden Harbor.\n\n" +
                "\u2022 Companions: https://github.com/shulinbao/eden-duo-companions",
            notes
        )
        assertEquals("Fixed\n\nA b c", DuoUpdate.plainNotes("## Fixed\n\n\n\nA `b` c"))
    }

    @Test
    fun longNotesAreCutAtAWord() {
        val long = (1..400).joinToString(" ") { "word$it" }
        val cut = DuoUpdate.plainNotes(long, maxChars = 100)
        assertTrue(cut.length <= 101)
        assertTrue(cut.endsWith("\u2026"))
        assertTrue(long.startsWith(cut.removeSuffix("\u2026")))
        assertFalse(cut.removeSuffix("\u2026").endsWith(" "))
        assertEquals("short", DuoUpdate.plainNotes("short", maxChars = 100))
    }

    @Test
    fun mapsInstallerStatuses() {
        // PackageInstaller.STATUS_* values (public API constants).
        assertEquals(InstallOutcome.SUCCESS, DuoUpdate.installOutcome(0, null))
        assertEquals(InstallOutcome.NEEDS_CONFIRMATION, DuoUpdate.installOutcome(-1, null))
        assertEquals(InstallOutcome.FAILED, DuoUpdate.installOutcome(1, "INSTALL_FAILED_INTERNAL"))
        assertEquals(InstallOutcome.BLOCKED, DuoUpdate.installOutcome(2, null))
        assertEquals(InstallOutcome.CANCELLED, DuoUpdate.installOutcome(3, null))
        assertEquals(InstallOutcome.INVALID, DuoUpdate.installOutcome(4, "INSTALL_PARSE_FAILED"))
        assertEquals(InstallOutcome.CONFLICT, DuoUpdate.installOutcome(5, "UPDATE_INCOMPATIBLE"))
        assertEquals(InstallOutcome.STORAGE, DuoUpdate.installOutcome(6, null))
        assertEquals(InstallOutcome.INCOMPATIBLE, DuoUpdate.installOutcome(7, null))
        assertEquals(InstallOutcome.FAILED, DuoUpdate.installOutcome(8, null))
        assertEquals(InstallOutcome.FAILED, DuoUpdate.installOutcome(42, null))
    }

    @Test
    fun aLowerVersionCodeIsADowngrade() {
        // Android's message for an older versionCode (status STATUS_FAILURE_INCOMPATIBLE).
        val message = "INSTALL_FAILED_VERSION_DOWNGRADE: Downgrade detected: Update version " +
            "code 34201485 is older than current 34254234"
        assertEquals(InstallOutcome.DOWNGRADE, DuoUpdate.installOutcome(7, message))
        assertEquals(InstallOutcome.DOWNGRADE, DuoUpdate.installOutcome(1, message))
        assertEquals(
            InstallOutcome.INCOMPATIBLE,
            DuoUpdate.installOutcome(7, "INSTALL_FAILED_OLDER_SDK")
        )
    }

    @Test
    fun aDowngradeReportedAsInvalidIsADowngrade() {
        // The AYN Thor reports an older versionCode as STATUS_FAILURE_INVALID (4).
        val message = "INSTALL_FAILED_VERSION_DOWNGRADE: Downgrade detected: Update version " +
            "code 34201485 is older than current 34254460"
        assertEquals(InstallOutcome.DOWNGRADE, DuoUpdate.installOutcome(4, message))
        assertEquals(InstallOutcome.INVALID, DuoUpdate.installOutcome(4, "INSTALL_PARSE_FAILED"))
        assertEquals(InstallOutcome.SUCCESS, DuoUpdate.installOutcome(0, message))
    }
}
