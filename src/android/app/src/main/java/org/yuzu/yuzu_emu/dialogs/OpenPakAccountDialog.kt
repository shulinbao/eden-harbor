// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

package org.yuzu.yuzu_emu.dialogs

import android.content.Context
import android.content.DialogInterface
import android.text.InputType
import android.view.View
import android.widget.EditText
import android.widget.LinearLayout
import android.widget.TextView
import android.widget.Toast
import androidx.fragment.app.FragmentActivity
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import kotlin.concurrent.thread
import org.yuzu.yuzu_emu.NativeLibrary

/**
 * Minimal OpenPak account UI: sign in, register and a signed-in view. Blocking account calls
 * (sign-in, register, profile) run off the main thread; results are posted back to the UI thread.
 */
object OpenPakAccountDialog {

    // OpenPak::Account::Status values (core/openpak/account.h).
    const val STATUS_OK = 0
    const val STATUS_INVALID_CREDENTIALS = 1
    const val STATUS_TWO_FACTOR_REQUIRED = 2
    const val STATUS_RATE_LIMITED = 3
    const val STATUS_SUSPENDED = 4
    const val STATUS_REGISTRATIONS_CLOSED = 5
    const val STATUS_SIGNED_OUT = 6
    const val STATUS_OFFLINE = 7
    const val STATUS_FAILED = 8

    fun statusMessage(status: Int): String = when (status) {
        STATUS_INVALID_CREDENTIALS -> "Invalid email or password."
        STATUS_TWO_FACTOR_REQUIRED ->
            "Two-step verification is required; sign in on the OpenPak website."
        STATUS_RATE_LIMITED -> "Too many attempts. Please wait and try again."
        STATUS_SUSPENDED -> "This account is suspended."
        STATUS_REGISTRATIONS_CLOSED -> "Registrations are currently closed."
        STATUS_SIGNED_OUT -> "Not signed in."
        STATUS_OFFLINE -> "Could not reach the OpenPak website."
        STATUS_FAILED -> "Something went wrong. Please try again."
        else -> "Success."
    }

    fun linkResultMessage(result: String): String =
        if (result.isEmpty()) "Linked your Nintendo account." else result

    /**
     * [onAccountChanged] is called on the UI thread whenever the signed-in account may have
     * changed (sign in, sign out, a profile read or a link), so a caller's status line can follow
     * the dialog without it having to be reopened.
     */
    fun show(activity: FragmentActivity, onAccountChanged: (() -> Unit)? = null) {
        if (NativeLibrary.openPakHasAccount()) {
            showAccount(activity, onAccountChanged)
        } else {
            showSignIn(activity, onAccountChanged)
        }
    }

    private fun dp(context: Context, value: Int): Int =
        (value * context.resources.displayMetrics.density).toInt()

    private fun showAccount(activity: FragmentActivity, onAccountChanged: (() -> Unit)? = null) {
        val dialog = MaterialAlertDialogBuilder(activity)
            .setTitle("OpenPak account")
            .setMessage("Loading\u2026")
            .setPositiveButton("Link current user", null)
            .setNeutralButton(android.R.string.ok, null)
            .setNegativeButton("Sign out", null)
            .create()

        dialog.setOnShowListener {
            dialog.getButton(DialogInterface.BUTTON_POSITIVE).setOnClickListener {
                thread {
                    val result = NativeLibrary.openPakLinkCurrentUser()
                    activity.runOnUiThread {
                        if (!activity.isFinishing && !activity.isDestroyed) {
                            Toast.makeText(
                                activity,
                                linkResultMessage(result),
                                Toast.LENGTH_LONG
                            ).show()
                        }
                        onAccountChanged?.invoke()
                    }
                }
            }
            dialog.getButton(DialogInterface.BUTTON_NEGATIVE).setOnClickListener {
                thread {
                    NativeLibrary.openPakSignOut()
                    activity.runOnUiThread {
                        if (!activity.isFinishing && !activity.isDestroyed) {
                            Toast.makeText(activity, "Signed out.", Toast.LENGTH_SHORT).show()
                        }
                        onAccountChanged?.invoke()
                    }
                }
                dialog.dismiss()
            }
        }
        dialog.show()

        thread {
            val profile = NativeLibrary.openPakMe()
            activity.runOnUiThread {
                if (activity.isFinishing || activity.isDestroyed || !dialog.isShowing) {
                    return@runOnUiThread
                }
                val status = profile?.status ?: STATUS_SIGNED_OUT
                val message = if (status == STATUS_OK && profile != null) {
                    val name = profile.displayName.ifEmpty { "OpenPak account" }
                    if (profile.emailVerified) {
                        "$name (verified)"
                    } else {
                        "$name (email not verified)"
                    }
                } else {
                    statusMessage(status)
                }
                dialog.setMessage(message)
                onAccountChanged?.invoke()
            }
        }
    }

    private fun showSignIn(activity: FragmentActivity, onAccountChanged: (() -> Unit)? = null) {
        val container = LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(activity, 24), dp(activity, 8), dp(activity, 24), 0)
        }

        fun addField(hint: String, inputType: Int): EditText {
            return EditText(activity).apply {
                this.hint = hint
                this.inputType = inputType
                container.addView(
                    this,
                    LinearLayout.LayoutParams(
                        LinearLayout.LayoutParams.MATCH_PARENT,
                        LinearLayout.LayoutParams.WRAP_CONTENT
                    )
                )
            }
        }

        val email = addField(
            "Email",
            InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_VARIATION_EMAIL_ADDRESS
        )
        val password = addField(
            "Password",
            InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_VARIATION_PASSWORD
        )
        val nickname = addField(
            "Nickname (register only)",
            InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_VARIATION_PERSON_NAME
        )

        val errorText = TextView(activity).apply {
            visibility = View.GONE
            setPadding(0, dp(activity, 8), 0, 0)
            container.addView(this)
        }

        val dialog = MaterialAlertDialogBuilder(activity)
            .setTitle("OpenPak account")
            .setMessage("Sign in to link your Nintendo account, or create a new account.")
            .setView(container)
            .setPositiveButton("Sign in", null)
            .setNeutralButton("Register", null)
            .setNegativeButton(android.R.string.cancel, null)
            .create()

        fun runAction(register: Boolean) {
            val emailText = email.text.toString().trim()
            val passwordText = password.text.toString()
            val nicknameText = nickname.text.toString().trim()
            if (emailText.isEmpty() || passwordText.isEmpty()) {
                errorText.text = "Enter an email and password."
                errorText.visibility = View.VISIBLE
                return
            }
            if (register && nicknameText.isEmpty()) {
                errorText.text = "Enter a nickname."
                errorText.visibility = View.VISIBLE
                return
            }
            errorText.visibility = View.GONE
            thread {
                val status = if (register) {
                    NativeLibrary.openPakRegister(emailText, passwordText, nicknameText, "", "")
                } else {
                    NativeLibrary.openPakSignIn(emailText, passwordText)
                }
                // Link the firmware user that is currently open, off the main thread.
                val linkResult = if (!register && status == STATUS_OK) {
                    NativeLibrary.openPakLinkCurrentUser()
                } else {
                    null
                }
                activity.runOnUiThread {
                    if (activity.isFinishing || activity.isDestroyed || !dialog.isShowing) {
                        return@runOnUiThread
                    }
                    if (status == STATUS_OK) {
                        dialog.dismiss()
                        if (register) {
                            Toast.makeText(
                                activity,
                                "Account created. Check your email to verify it.",
                                Toast.LENGTH_LONG
                            ).show()
                            onAccountChanged?.invoke()
                        } else {
                            Toast.makeText(
                                activity,
                                linkResultMessage(linkResult ?: "Link failed."),
                                Toast.LENGTH_LONG
                            ).show()
                            onAccountChanged?.invoke()
                            showAccount(activity, onAccountChanged)
                        }
                    } else {
                        errorText.text = statusMessage(status)
                        errorText.visibility = View.VISIBLE
                    }
                }
            }
        }

        dialog.setOnShowListener {
            dialog.getButton(DialogInterface.BUTTON_POSITIVE).setOnClickListener {
                runAction(false)
            }
            dialog.getButton(DialogInterface.BUTTON_NEUTRAL).setOnClickListener {
                runAction(true)
            }
        }
        dialog.show()
    }
}
