// SPDX-FileCopyrightText: Copyright 2026 Eden Harbor
// SPDX-License-Identifier: GPL-3.0-or-later

package org.yuzu.yuzu_emu.harbor

import android.Manifest
import android.app.PendingIntent
import android.content.Intent
import android.content.pm.PackageManager
import android.os.Build
import androidx.annotation.Keep
import androidx.core.app.NotificationCompat
import androidx.core.app.NotificationManagerCompat
import androidx.core.content.ContextCompat
import org.yuzu.yuzu_emu.NativeLibrary
import org.yuzu.yuzu_emu.R
import org.yuzu.yuzu_emu.YuzuApplication
import org.yuzu.yuzu_emu.activities.EmulationActivity
import org.yuzu.yuzu_emu.model.Game
import org.yuzu.yuzu_emu.ui.main.MainActivity
import org.yuzu.yuzu_emu.utils.GameHelper

/**
 * [Eden Harbor] A friend invitation that arrived through the OpenPak push
 * (friend_invitation_received) becomes an Android notification: tap it to go into the game the
 * invitation is for. The native friends push consumer calls [notifyInvitation] through JNI
 * (jni/native.cpp, Service::Friend::SetInvitationNotifier).
 */
@Keep
object InvitationNotifier {
    private const val NOTIFICATION_ID = 0x2004
    private const val CHANNEL_ID = "friend_invitation_channel"

    @JvmStatic
    fun notifyInvitation(titleId: String, sender: String, invitationId: Long) {
        val context = YuzuApplication.appContext
        if (Build.VERSION.SDK_INT >= 33 &&
            ContextCompat.checkSelfPermission(context, Manifest.permission.POST_NOTIFICATIONS) !=
            PackageManager.PERMISSION_GRANTED
        ) {
            return
        }
        val game = resolveGame(titleId)
        val who = sender.ifEmpty { context.getString(R.string.app_name) }
        val text = if (game != null) {
            "$who é‚€è¯·ä½ ä¸€èµ·çŽ©ã€Š${game.title}ã€‹"
        } else {
            "$who é‚€è¯·ä½ ä¸€èµ·æ¸¸æˆ"
        }

        val contentIntent = if (NativeLibrary.isRunning()) {
            // Already in an emulation session: bring it back to the front instead of reloading.
            Intent(context, EmulationActivity::class.java).apply {
                addFlags(Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_ACTIVITY_SINGLE_TOP)
            }
        } else if (game != null) {
            game.launchIntent.apply {
                addFlags(Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_ACTIVITY_CLEAR_TOP)
            }
        } else {
            Intent(context, MainActivity::class.java).apply {
                addFlags(Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_ACTIVITY_SINGLE_TOP)
            }
        }

        val pendingIntent = PendingIntent.getActivity(
            context,
            NOTIFICATION_ID,
            contentIntent,
            PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE
        )
        val builder = NotificationCompat.Builder(context, CHANNEL_ID)
            .setSmallIcon(R.drawable.ic_stat_notification_logo)
            .setContentTitle(context.getString(R.string.app_name))
            .setContentText(text)
            .setStyle(NotificationCompat.BigTextStyle().bigText(text))
            .setPriority(NotificationCompat.PRIORITY_HIGH)
            .setCategory(NotificationCompat.CATEGORY_SOCIAL)
            .setAutoCancel(true)
            .setContentIntent(pendingIntent)
        NotificationManagerCompat.from(context).notify(NOTIFICATION_ID, builder.build())
    }

    /** The title id arrives as 16 hex digits (or empty); Game.programId is the decimal string. */
    private fun resolveGame(titleId: String): Game? {
        val cleaned = titleId.trim().lowercase().removePrefix("0x")
        if (cleaned.isEmpty()) return null
        val decimal = try {
            java.lang.Long.parseUnsignedLong(cleaned, 16).toString()
        } catch (e: NumberFormatException) {
            return null
        }
        GameHelper.cachedGameList.find { it.programId == decimal }?.let { return it }
        return try {
            GameHelper.getGames().find { it.programId == decimal }
        } catch (e: Exception) {
            null
        }
    }
}
