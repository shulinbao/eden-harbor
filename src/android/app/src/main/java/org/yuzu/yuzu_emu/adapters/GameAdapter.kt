// SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

package org.yuzu.yuzu_emu.adapters

import android.content.DialogInterface
import android.text.Html
import android.view.LayoutInflater
import android.view.ViewGroup
import android.widget.ImageView
import android.widget.Toast
import androidx.appcompat.app.AppCompatActivity
import androidx.core.content.pm.ShortcutInfoCompat
import androidx.core.content.pm.ShortcutManagerCompat
import androidx.documentfile.provider.DocumentFile
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.lifecycleScope
import androidx.navigation.findNavController
import androidx.preference.PreferenceManager
import androidx.viewbinding.ViewBinding
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import org.yuzu.yuzu_emu.HomeNavigationDirections
import org.yuzu.yuzu_emu.R
import org.yuzu.yuzu_emu.YuzuApplication
import org.yuzu.yuzu_emu.databinding.CardGameListBinding
import org.yuzu.yuzu_emu.databinding.CardGameGridBinding
import org.yuzu.yuzu_emu.databinding.CardGameCarouselBinding
import org.yuzu.yuzu_emu.model.Game
import org.yuzu.yuzu_emu.model.GamesViewModel
import org.yuzu.yuzu_emu.utils.GameIconUtils
import org.yuzu.yuzu_emu.utils.GameMetadata
import org.yuzu.yuzu_emu.utils.ViewUtils.marquee
import org.yuzu.yuzu_emu.viewholder.AbstractViewHolder
import androidx.core.net.toUri
import androidx.core.content.edit
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import org.yuzu.yuzu_emu.NativeLibrary
import org.yuzu.yuzu_emu.databinding.CardGameGridCompactBinding
import org.yuzu.yuzu_emu.features.settings.model.BooleanSetting
import org.yuzu.yuzu_emu.features.settings.model.Settings

class GameAdapter(private val activity: AppCompatActivity) :
    AbstractDiffAdapter<Game, GameAdapter.GameViewHolder>(exact = false) {

    companion object {
        const val VIEW_TYPE_GRID = 0
        const val VIEW_TYPE_GRID_COMPACT = 1
        const val VIEW_TYPE_LIST = 2
        const val VIEW_TYPE_CAROUSEL = 3
    }

    private var viewType = 0

    // [Eden Harbor] OpenPak badges and version checks wait until the game library (with its
    // updates/DLC) has finished loading: before that the installed version is not known yet,
    // which made the card show a wrong "update required" / "unsupported online" badge.
    @Volatile private var libraryReady = false

    fun setLibraryReady(ready: Boolean) {
        if (ready != libraryReady) {
            libraryReady = ready
            notifyDataSetChanged()
        }
    }

    // [OpenPak] lowercase 16-digit hex title id -> players currently online, refreshed from
    // openpak.org/api/v1/status (see GamesFragment.fetchOpenPakOnlineCounts).
    private var onlineCounts: Map<String, Int> = emptyMap()

    fun setOnlineCounts(counts: Map<String, Int>) {
        if (counts != onlineCounts) {
            onlineCounts = counts
            notifyDataSetChanged()
        }
    }

    // [OpenPak] lowercase 16-digit hex title ids supported by OpenPak (console "Switch"),
    // fetched from openpak.org/api/v1/titles (see GamesFragment.fetchOpenPakTitles).
    private var supportedTitles: Set<String> = emptySet()

    fun setSupportedTitles(titles: Set<String>) {
        if (titles != supportedTitles) {
            supportedTitles = titles
            notifyDataSetChanged()
        }
    }

    // [Eden Harbor] OpenPak's aauth version gate requires the latest title version: nx-baas
    // internal/dauth/versiongate.go compares the installed title version with the highest key
    // of borntohonk/titledb versions.json and answers 0111 (-> 2124-3001) when it is older.
    // Those latest versions (lowercase 16-hex title id -> u32 version) let the yellow badge
    // name the version to update to.
    private var requiredVersions: Map<String, Long> = emptyMap()

    fun setRequiredVersions(versions: Map<String, Long>) {
        if (versions != requiredVersions) {
            requiredVersions = versions
            notifyDataSetChanged()
        }
    }

    // [OpenPak] per-title aauth verdict, cached so the list does not re-ask the server per bind.
    // Key = "16hex-title-id:08x-cnmt-version"; value = NativeLibrary.OPENPAK_VERSION_* (ok /
    // update required / error). A missing key means "not checked yet".
    private val versionStates = java.util.concurrent.ConcurrentHashMap<String, Int>()
    private val versionChecksInFlight = java.util.concurrent.ConcurrentHashMap.newKeySet<String>()

    // Eden Duo: companion badges on the cards (DualScreenBadges).
    val dualScreenBadges = org.yuzu.yuzu_emu.duo.DualScreenBadges(this, activity)

    override fun onBindViewHolder(holder: GameViewHolder, position: Int, payloads: MutableList<Any>) {
        if (!dualScreenBadges.bindPayload(holder.binding.root, position, payloads)) {
            super.onBindViewHolder(holder, position, payloads)
        }
    }

    fun setViewType(type: Int) {
        viewType = type
        notifyDataSetChanged()
    }

    public var cardSize: Int = 0
        private set

    fun setCardSize(size: Int) {
        if (cardSize != size && size > 0) {
            cardSize = size
            notifyDataSetChanged()
        }
    }

    override fun getItemViewType(position: Int): Int = viewType

    override fun onBindViewHolder(holder: GameViewHolder, position: Int) {
        super.onBindViewHolder(holder, position)
        when (getItemViewType(position)) {
            VIEW_TYPE_LIST -> {
                val listBinding = holder.binding as CardGameListBinding
                listBinding.cardGameList.scaleX = 1f
                listBinding.cardGameList.scaleY = 1f
                listBinding.cardGameList.alpha = 1f
                // Reset layout params to XML defaults
                listBinding.root.layoutParams.width = ViewGroup.LayoutParams.MATCH_PARENT
                listBinding.root.layoutParams.height = ViewGroup.LayoutParams.WRAP_CONTENT
            }

            VIEW_TYPE_GRID -> {
                val gridBinding = holder.binding as CardGameGridBinding
                gridBinding.cardGameGrid.scaleX = 1f
                gridBinding.cardGameGrid.scaleY = 1f
                gridBinding.cardGameGrid.alpha = 1f
                // Reset layout params to XML defaults
                gridBinding.root.layoutParams.width = ViewGroup.LayoutParams.MATCH_PARENT
                gridBinding.root.layoutParams.height = ViewGroup.LayoutParams.WRAP_CONTENT
            }

            VIEW_TYPE_GRID_COMPACT -> {
                val gridCompactBinding = holder.binding as CardGameGridCompactBinding
                gridCompactBinding.cardGameGridCompact.scaleX = 1f
                gridCompactBinding.cardGameGridCompact.scaleY = 1f
                gridCompactBinding.cardGameGridCompact.alpha = 1f
                // Reset layout params to XML defaults (same as normal grid)
                gridCompactBinding.root.layoutParams.width = ViewGroup.LayoutParams.MATCH_PARENT
                gridCompactBinding.root.layoutParams.height = ViewGroup.LayoutParams.WRAP_CONTENT
            }

            VIEW_TYPE_CAROUSEL -> {
                val carouselBinding = holder.binding as CardGameCarouselBinding
                // soothens transient flickering
                carouselBinding.cardGameCarousel.scaleY = 0f
                carouselBinding.cardGameCarousel.alpha = 0f
            }
        }
    }

    override fun onCreateViewHolder(parent: ViewGroup, viewType: Int): GameViewHolder {
        val binding = when (viewType) {
            VIEW_TYPE_LIST -> CardGameListBinding.inflate(
                LayoutInflater.from(parent.context),
                parent,
                false
            )

            VIEW_TYPE_GRID -> CardGameGridBinding.inflate(
                LayoutInflater.from(parent.context),
                parent,
                false
            )

            VIEW_TYPE_GRID_COMPACT -> CardGameGridCompactBinding.inflate(
                LayoutInflater.from(parent.context),
                parent,
                false
            )

            VIEW_TYPE_CAROUSEL -> CardGameCarouselBinding.inflate(
                LayoutInflater.from(parent.context),
                parent,
                false
            )

            else -> throw IllegalArgumentException("Invalid view type")
        }
        return GameViewHolder(binding, viewType)
    }

    inner class GameViewHolder(
        internal val binding: ViewBinding,
        private val viewType: Int
    ) : AbstractViewHolder<Game>(binding) {

        // [OpenPak] The authoritative "is this version accepted" signal is aauth, not a hardcoded
        // version table: POST /v5/application_auth_token answers 400
        // {"errors":[{"code":"0111"}]} ("application update is required") when the version is
        // behind. The verdict is resolved asynchronously (network) and cached per
        // (program id + CNMT version) in versionStates.

        private fun displayTitle(model: Game): CharSequence {
            val base = model.title.replace("[\\t\\n\\r]+".toRegex(), " ")
            if (!libraryReady) return base
            val id = (model.programId.toLongOrNull() ?: 0L).toString(16).padStart(16, '0')

            // Not in the OpenPak Switch catalog: show only the "unsupported" yellow badge.
            if (id !in supportedTitles) {
                val badge = "\u26A0 " + binding.root.context.getString(R.string.openpak_badge_unsupported)
                val text = android.text.SpannableStringBuilder(base).append("  ").append(badge)
                text.setSpan(
                    android.text.style.ForegroundColorSpan(0xFFFF9800.toInt()),
                    text.length - badge.length,
                    text.length,
                    android.text.Spannable.SPAN_EXCLUSIVE_EXCLUSIVE
                )
                return text
            }

            val count = onlineCounts[id] ?: 0
            val text = android.text.SpannableStringBuilder(base)

            // Yellow "version wrong" badge. aauth 0111 means the installed version is older than
            // the latest one OpenPak requires; when the required version is known from the same
            // table (versions.json), name it so the user knows what to update to.
            val required = requiredVersions[id]
            val installed = GameMetadata.getTitleVersion(model.path)
            val outdated = resolveVersionState(model, id) == NativeLibrary.OPENPAK_VERSION_UPDATE_REQUIRED ||
                (required != null && required > 0L && installed >= 0L && installed < required)
            if (outdated) {
                val label = if (required != null && required > 0L) {
                    binding.root.context.getString(
                        R.string.openpak_badge_version_wrong_to,
                        required,
                        "%08X".format(required)
                    )
                } else {
                    binding.root.context.getString(R.string.openpak_badge_version_wrong)
                }
                val badge = "\u26A0 " + label
                val start = text.length + 2
                text.append("  ").append(badge)
                text.setSpan(
                    android.text.style.ForegroundColorSpan(0xFFFF9800.toInt()),
                    start,
                    start + badge.length,
                    android.text.Spannable.SPAN_EXCLUSIVE_EXCLUSIVE
                )
            }
            if (count > 0) {
                val badge = "\u2022 " + binding.root.context.getString(R.string.openpak_badge_online, count)
                val start = text.length + 2
                text.append("  ").append(badge)
                text.setSpan(
                    android.text.style.ForegroundColorSpan(0xFF4CAF50.toInt()),
                    start,
                    start + badge.length,
                    android.text.Spannable.SPAN_EXCLUSIVE_EXCLUSIVE
                )
            }
            return text
        }

        /// Returns the cached aauth verdict for this game, kicking off the (network) check on a
        /// background thread the first time. Never blocks; an unchecked game returns
        /// [NativeLibrary.OPENPAK_VERSION_OK] so no yellow badge shows until the answer lands.
        private fun resolveVersionState(model: Game, id: String): Int {
            if (!libraryReady) return NativeLibrary.OPENPAK_VERSION_OK
            val cnmt = GameMetadata.getTitleVersion(model.path)
            // A CNMT version of 0 is a real "base game with no update" case (e.g. Big Brain
            // Academy v0) that aauth answers 0111 for — so do NOT skip it. Only skip when the
            // title is clearly not a real game (no valid program id).
            if (cnmt <= 0L && (id.isEmpty() || id.all { it == '0' })) {
                return NativeLibrary.OPENPAK_VERSION_OK
            }
            val versionHex = "%08x".format(cnmt and 0xFFFFFFFFL)
            val key = "$id:$versionHex"
            versionStates[key]?.let { return it }

            if (versionChecksInFlight.add(key)) {
                Thread {
                    val result = try {
                        NativeLibrary.openPakCheckVersion(id, versionHex)
                    } catch (e: Exception) {
                        NativeLibrary.OPENPAK_VERSION_ERROR
                    }
                    versionStates[key] = result
                    versionChecksInFlight.remove(key)
                    activity.runOnUiThread { notifyDataSetChanged() }
                }.start()
            }
            return NativeLibrary.OPENPAK_VERSION_OK
        }

        override fun bind(model: Game) {
            when (viewType) {
                VIEW_TYPE_LIST -> bindListView(model)
                VIEW_TYPE_GRID -> bindGridView(model)
                VIEW_TYPE_CAROUSEL -> bindCarouselView(model)
                VIEW_TYPE_GRID_COMPACT -> bindGridCompactView(model)
            }
            dualScreenBadges.bind(binding.root, model)
        }

        private fun bindListView(model: Game) {
            val listBinding = binding as CardGameListBinding

            listBinding.imageGameScreen.scaleType = ImageView.ScaleType.CENTER_CROP
            GameIconUtils.loadGameIcon(model, listBinding.imageGameScreen)

            listBinding.textGameTitle.text = displayTitle(model)
            listBinding.textGameDeveloper.text = model.developer

            listBinding.textGameTitle.marquee()
            listBinding.cardGameList.setOnClickListener { onClick(model) }
            listBinding.cardGameList.setOnLongClickListener { onLongClick(model) }

            // Reset layout params to XML defaults
            listBinding.root.layoutParams.width = ViewGroup.LayoutParams.MATCH_PARENT
            listBinding.root.layoutParams.height = ViewGroup.LayoutParams.WRAP_CONTENT
        }

        private fun bindGridView(model: Game) {
            val gridBinding = binding as CardGameGridBinding

            gridBinding.imageGameScreen.scaleType = ImageView.ScaleType.CENTER_CROP
            GameIconUtils.loadGameIcon(model, gridBinding.imageGameScreen)

            gridBinding.textGameTitle.text = displayTitle(model)

            gridBinding.textGameTitle.marquee()
            gridBinding.cardGameGrid.setOnClickListener { onClick(model) }
            gridBinding.cardGameGrid.setOnLongClickListener { onLongClick(model) }

            // Reset layout params to XML defaults
            gridBinding.root.layoutParams.width = ViewGroup.LayoutParams.MATCH_PARENT
            gridBinding.root.layoutParams.height = ViewGroup.LayoutParams.WRAP_CONTENT
        }

        private fun bindGridCompactView(model: Game) {
            val gridCompactBinding = binding as CardGameGridCompactBinding

            gridCompactBinding.imageGameScreenCompact.scaleType = ImageView.ScaleType.CENTER_CROP
            GameIconUtils.loadGameIcon(model, gridCompactBinding.imageGameScreenCompact)

            gridCompactBinding.textGameTitleCompact.text = displayTitle(model)

            gridCompactBinding.textGameTitleCompact.marquee()
            gridCompactBinding.cardGameGridCompact.setOnClickListener { onClick(model) }
            gridCompactBinding.cardGameGridCompact.setOnLongClickListener { onLongClick(model) }

            // Reset layout params to XML defaults (same as normal grid)
            gridCompactBinding.root.layoutParams.width = ViewGroup.LayoutParams.MATCH_PARENT
            gridCompactBinding.root.layoutParams.height = ViewGroup.LayoutParams.WRAP_CONTENT
        }

        private fun bindCarouselView(model: Game) {
            val carouselBinding = binding as CardGameCarouselBinding

            carouselBinding.imageGameScreen.scaleType = ImageView.ScaleType.CENTER_CROP
            GameIconUtils.loadGameIcon(model, carouselBinding.imageGameScreen)

            carouselBinding.textGameTitle.text = displayTitle(model)
            carouselBinding.textGameTitle.marquee()
            carouselBinding.cardGameCarousel.setOnClickListener { onClick(model) }
            carouselBinding.cardGameCarousel.setOnLongClickListener { onLongClick(model) }

            carouselBinding.imageGameScreen.contentDescription =
                binding.root.context.getString(R.string.game_image_desc, model.title)

            // Ensure zero-heighted-full-width cards for carousel
            carouselBinding.root.layoutParams.width = cardSize
        }

        fun onClick(game: Game) {
            val gameExists = DocumentFile.fromSingleUri(
                YuzuApplication.appContext,
                game.path.toUri()
            )?.exists() == true

            if (!gameExists) {
                Toast.makeText(
                    YuzuApplication.appContext,
                    R.string.loader_error_file_not_found,
                    Toast.LENGTH_LONG
                ).show()

                ViewModelProvider(activity)[GamesViewModel::class.java].reloadGames(true)
                return
            }

            val launch: () -> Unit = {
                val preferences =
                    PreferenceManager.getDefaultSharedPreferences(YuzuApplication.appContext)
                preferences.edit {
                    putLong(
                        game.keyLastPlayedTime,
                        System.currentTimeMillis()
                    )
                }

                activity.lifecycleScope.launch {
                    withContext(Dispatchers.IO) {
                        val shortcut =
                            ShortcutInfoCompat.Builder(YuzuApplication.appContext, game.path)
                                .setShortLabel(game.title)
                                .setIcon(GameIconUtils.getShortcutIcon(activity, game))
                                .setIntent(game.launchIntent)
                                .build()
                        ShortcutManagerCompat.pushDynamicShortcut(
                            YuzuApplication.appContext,
                            shortcut
                        )
                    }
                }

                val action = HomeNavigationDirections.actionGlobalEmulationActivity(game, true)
                binding.root.findNavController().navigate(action)
            }

            if (NativeLibrary.gameRequiresFirmware(game.programId) && !NativeLibrary.isFirmwareAvailable()) {
                MaterialAlertDialogBuilder(activity)
                    .setTitle(R.string.loader_requires_firmware)
                    .setMessage(
                        Html.fromHtml(
                            activity.getString(R.string.loader_requires_firmware_description),
                            Html.FROM_HTML_MODE_LEGACY
                        )
                    )
                    .setPositiveButton(android.R.string.ok) { _: DialogInterface?, _: Int ->
                        launch()
                    }
                    .setNegativeButton(android.R.string.cancel) { _, _ -> }
                    .show()
            } else {
                launch()
            }
        }

        fun onLongClick(game: Game): Boolean {
            val action = HomeNavigationDirections.actionGlobalPerGamePropertiesFragment(game)
            binding.root.findNavController().navigate(action)
            return true
        }
    }
}
