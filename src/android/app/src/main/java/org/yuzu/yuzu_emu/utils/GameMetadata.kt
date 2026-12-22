// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

package org.yuzu.yuzu_emu.utils

object GameMetadata {
    external fun getIsValid(path: String): Boolean

    external fun getTitle(path: String): String

    external fun getProgramId(path: String): String

    external fun getDeveloper(path: String): String

    external fun getVersion(path: String, reload: Boolean): String

    /**
     * The title's CNMT title version (u32), of the applied update else the base; 0 when it cannot
     * be read. This is what aauth compares (`%08x`), not the NACP display string from [getVersion].
     */
    external fun getTitleVersion(path: String): Long

    external fun getIcon(path: String): ByteArray

    external fun getBanner(path: String): ByteArray

    external fun getLogo(path: String): ByteArray

    external fun getIsHomebrew(path: String): Boolean

    external fun resetMetadata()
}
