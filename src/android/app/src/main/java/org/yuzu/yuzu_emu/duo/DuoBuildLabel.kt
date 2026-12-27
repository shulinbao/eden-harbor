// SPDX-FileCopyrightText: Copyright 2026 Eden DSMod fork
// SPDX-License-Identifier: GPL-3.0-or-later

package org.yuzu.yuzu_emu.duo

/**
 * Eden Harbor: the build label of the in-game overlay. A release is named by its version
 * ("Eden Harbor 1.3.1", the Android versionName set in duo.gradle); any other build keeps the
 * commit id the overlay showed before, so a beta or dev build still says which commit it is.
 */
object DuoBuildLabel {
    // A release is a bare version ("1.3.1", "1.3.2.1") or a spaced channel name ("0.4 alpha").
    // Build-type suffixes and hyphenated pre-releases ("1.3.1-beta.17") stay non-releases and
    // keep the commit id.
    private val release = Regex("""\d+\.\d+(?:\.\d+){0,2}(?: (?:alpha|beta|rc))?""", RegexOption.IGNORE_CASE)

    /**
     * [versionName]: the app's versionName; [buildVersion]: the native build version
     * ("<10-char commit>-<branch>", or a tag). The overlay shows the first dash-separated part
     * of [buildVersion] for non-releases, as upstream does.
     */
    fun overlay(versionName: String, buildVersion: String): String =
        if (release.matches(versionName)) {
            "Eden Harbor $versionName"
        } else {
            buildVersion.split("-").getOrNull(0) ?: ""
        }
}
