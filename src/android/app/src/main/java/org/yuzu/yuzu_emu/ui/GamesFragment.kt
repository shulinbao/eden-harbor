// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

package org.yuzu.yuzu_emu.ui

import android.annotation.SuppressLint
import android.content.Context
import android.content.Intent
import android.content.res.Configuration
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import org.json.JSONObject
import android.view.LayoutInflater
import android.view.View
import android.view.ViewGroup
import android.view.inputmethod.InputMethodManager
import android.widget.PopupMenu
import android.widget.Toast
import androidx.activity.result.contract.ActivityResultContracts
import androidx.appcompat.app.AppCompatActivity
import androidx.core.view.ViewCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.doOnPreDraw
import androidx.core.view.updatePadding
import androidx.core.widget.doOnTextChanged
import androidx.fragment.app.Fragment
import androidx.fragment.app.activityViewModels
import androidx.navigation.fragment.findNavController
import androidx.preference.PreferenceManager
import androidx.recyclerview.widget.RecyclerView
import androidx.recyclerview.widget.ConcatAdapter
import androidx.recyclerview.widget.GridLayoutManager
import androidx.recyclerview.widget.LinearLayoutManager
import androidx.swiperefreshlayout.widget.SwipeRefreshLayout
import org.yuzu.yuzu_emu.HomeNavigationDirections
import org.yuzu.yuzu_emu.NativeLibrary
import org.yuzu.yuzu_emu.R
import org.yuzu.yuzu_emu.YuzuApplication
import org.yuzu.yuzu_emu.adapters.GameAdapter
import org.yuzu.yuzu_emu.databinding.FragmentGamesBinding
import org.yuzu.yuzu_emu.features.settings.model.BooleanSetting
import org.yuzu.yuzu_emu.model.AppletInfo
import org.yuzu.yuzu_emu.model.Game
import org.yuzu.yuzu_emu.model.GamesViewModel
import org.yuzu.yuzu_emu.model.HomeViewModel
import org.yuzu.yuzu_emu.ui.main.MainActivity
import org.yuzu.yuzu_emu.utils.ViewUtils.setVisible
import org.yuzu.yuzu_emu.utils.collect
import info.debatty.java.stringsimilarity.Jaccard
import info.debatty.java.stringsimilarity.JaroWinkler
import java.util.Locale
import androidx.core.content.edit

class GamesFragment : Fragment() {
    private var _binding: FragmentGamesBinding? = null
    private val binding get() = _binding!!

    private var originalHeaderTopMargin: Int? = null
    private var originalHeaderBottomMargin: Int? = null
    private var originalHeaderRightMargin: Int? = null
    private var originalHeaderLeftMargin: Int? = null

    private var lastViewType: Int = GameAdapter.VIEW_TYPE_GRID
    private var pendingPostReloadListSettle = false
    private var pendingPostReloadListSettleGeneration = 0
    private var gameListSubmitGeneration = 0
    private var committedGameListSubmitGeneration = 0

    companion object {
        private const val SEARCH_TEXT = "SearchText"
        private const val PREF_SORT_TYPE = "GamesSortType"
    }

    // [OpenPak] players online per title, refreshed from the public status endpoint
    // (GET https://openpak.org/api/v1/status -> {"titles":[{"title_id":"...","players":N},...]}).
    private val onlineCountsHandler = Handler(Looper.getMainLooper())
    @Volatile private var onlineCountsPolling = false
    // [Eden Harbor] Online-support/version badges are checked only after the game library has
    // loaded (updates and DLC included). Before that the version is unknown and the list still
    // only holds the cached entries, so the checks produced wrong badges/errors.
    @Volatile private var openPakChecksReady = false

    private val onlineCountsPoll = object : Runnable {
        override fun run() {
            if (!openPakChecksReady || gamesViewModel.isReloading.value) {
                if (onlineCountsPolling) {
                    onlineCountsHandler.postDelayed(this, 500L)
                }
                return
            }
            Thread {
                try {
                    val counts = fetchOpenPakOnlineCounts()
                    // An empty answer means the fetch failed; keep the last known counts.
                    if (!counts.isNullOrEmpty()) {
                        onlineCountsHandler.post {
                            if (_binding != null && ::gameAdapter.isInitialized) {
                                gameAdapter.setOnlineCounts(counts)
                            }
                        }
                    }
                    val titles = fetchOpenPakTitles()
                    // An empty answer means the fetch failed; keep the last known set.
                    if (!titles.isNullOrEmpty()) {
                        onlineCountsHandler.post {
                            if (_binding != null && ::gameAdapter.isInitialized) {
                                gameAdapter.setSupportedTitles(titles)
                            }
                        }
                    }
                    // [Eden Harbor] OpenPak's aauth version gate compares the installed title
                    // version with the latest one in titledb's versions.json (nx-baas
                    // internal/dauth/versiongate.go). Fetch the same table so the yellow
                    // "version wrong" badge can name the version to update to. It is ~1.8 MiB,
                    // so refresh rarely; a failed fetch keeps the last known table.
                    val now = System.currentTimeMillis()
                    if (requiredVersions.isEmpty() ||
                        now - requiredVersionsFetchedAt > 6 * 60 * 60 * 1000L) {
                        val versions = fetchOpenPakRequiredVersions()
                        if (!versions.isNullOrEmpty()) {
                            requiredVersions = versions
                            requiredVersionsFetchedAt = now
                            onlineCountsHandler.post {
                                if (_binding != null && ::gameAdapter.isInitialized) {
                                    gameAdapter.setRequiredVersions(versions)
                                }
                            }
                        }
                    }
                } catch (e: Exception) {
                    // ignore, retry on the next tick
                }
                if (onlineCountsPolling) {
                    onlineCountsHandler.postDelayed(this, 30_000L)
                }
            }.start()
        }
    }

    private fun fetchOpenPakOnlineCounts(): Map<String, Int>? {
        try {
            val conn = java.net.URL(
                "https://openpak.org/api/v1/status"
            ).openConnection() as java.net.HttpURLConnection
            conn.connectTimeout = 5000
            conn.readTimeout = 5000
            try {
                if (conn.responseCode != 200) return null
                val body = conn.inputStream.bufferedReader().use { it.readText() }
                val obj = JSONObject(body)
                val arr = obj.optJSONArray("titles") ?: return null
                val out = HashMap<String, Int>()
                for (i in 0 until arr.length()) {
                    val t = arr.optJSONObject(i) ?: continue
                    val tid = t.optString("title_id")
                    val players = t.optInt("players", 0)
                    if (tid.isNotEmpty() && players > 0) {
                        out[tid.lowercase()] = players
                    }
                }
                return out
            } finally {
                conn.disconnect()
            }
        } catch (_: Exception) {
            return null
        }
    }

    private fun fetchOpenPakTitles(): Set<String>? {
        try {
            val conn = java.net.URL(
                "https://openpak.org/api/v1/titles"
            ).openConnection() as java.net.HttpURLConnection
            conn.connectTimeout = 5000
            conn.readTimeout = 5000
            try {
                if (conn.responseCode != 200) return null
                val body = conn.inputStream.bufferedReader().use { it.readText() }
                val obj = JSONObject(body)
                val arr = obj.optJSONArray("titles") ?: return null
                val out = HashSet<String>()
                for (i in 0 until arr.length()) {
                    val t = arr.optJSONObject(i) ?: continue
                    if (t.optString("console") != "Switch") continue
                    // [Eden Harbor] Only titles OpenPak actually runs online belong in the
                    // "supported" set behind the yellow "不支持联机" badge. The API also carries
                    // the wish-list (status "requestable", e.g. Pokemon Sword / Shield, progress 0,
                    // "not started") and "alpha" plus "no-multiplayer" entries, and a beta title
                    // can still declare its online features unsupported (e.g. Big Brain Academy:
                    // "Online Multiplayer" false). Require status live/beta, at least one supported
                    // feature, and no explicitly unsupported "Online Multiplayer" feature.
                    val status = t.optString("status")
                    if (status != "live" && status != "beta") continue
                    val features = t.optJSONArray("features")
                    var onlineSupported = false
                    if (features != null) {
                        for (j in 0 until features.length()) {
                            val f = features.optJSONObject(j) ?: continue
                            val supported = f.optBoolean("supported", false)
                            if (!supported &&
                                f.optString("label").contains("Online Multiplayer", ignoreCase = true)) {
                                onlineSupported = false
                                break
                            }
                            if (supported) onlineSupported = true
                        }
                    }
                    if (!onlineSupported) continue
                    val ids = t.optJSONArray("title_ids")
                    if (ids != null) {
                        for (j in 0 until ids.length()) {
                            val tid = ids.optString(j)
                            if (tid.isNotEmpty()) out.add(tid.lowercase())
                        }
                    } else {
                        val tid = t.optString("title_id")
                        if (tid.isNotEmpty()) out.add(tid.lowercase())
                    }
                }
                return out
            } finally {
                conn.disconnect()
            }
        } catch (_: Exception) {
            return null
        }
    }

    // [Eden Harbor] OpenPak's required (latest) title versions: borntohonk/titledb
    // versions.json, the table nx-baas's aauth version gate reads
    // (openpak/nx-baas internal/dauth/versiongate.go). Each base title id maps version
    // number -> release date; the highest number is the one aauth requires. Titles missing
    // here are not gated by OpenPak.
    @Volatile private var requiredVersions: Map<String, Long> = emptyMap()
    private var requiredVersionsFetchedAt = 0L

    private fun fetchOpenPakRequiredVersions(): Map<String, Long>? {
        try {
            val conn = java.net.URL(
                "https://raw.githubusercontent.com/borntohonk/titledb/master/versions.json"
            ).openConnection() as java.net.HttpURLConnection
            conn.connectTimeout = 8000
            conn.readTimeout = 15000
            try {
                if (conn.responseCode != 200) return null
                val body = conn.inputStream.bufferedReader().use { it.readText() }
                val obj = JSONObject(body)
                val out = HashMap<String, Long>()
                val ids = obj.keys()
                while (ids.hasNext()) {
                    val tid = ids.next().lowercase()
                    val versions = obj.optJSONObject(tid) ?: continue
                    var best = 0L
                    val vk = versions.keys()
                    while (vk.hasNext()) {
                        val v = vk.next().toLongOrNull() ?: continue
                        if (v > best) best = v
                    }
                    if (best > 0L) out[tid] = best
                }
                return out
            } finally {
                conn.disconnect()
            }
        } catch (_: Exception) {
            return null
        }
    }

    private val gamesViewModel: GamesViewModel by activityViewModels()
    private val homeViewModel: HomeViewModel by activityViewModels()
    private lateinit var gameAdapter: GameAdapter
    // Eden Duo: companion games not in the library, after the games (UnownedCompanionGamesAdapter).
    private lateinit var unownedAdapter: org.yuzu.yuzu_emu.duo.UnownedCompanionGamesAdapter

    private val preferences =
        PreferenceManager.getDefaultSharedPreferences(YuzuApplication.appContext)

    private lateinit var mainActivity: MainActivity
    private val getGamesDirectory =
        registerForActivityResult(ActivityResultContracts.OpenDocumentTree()) { result ->
            if (result != null) {
                mainActivity.processGamesDir(result, true)
            }
        }

    private fun getCurrentViewType(): Int {
        val isLandscape = resources.configuration.orientation == Configuration.ORIENTATION_LANDSCAPE
        val key = if (isLandscape) CarouselRecyclerView.CAROUSEL_VIEW_TYPE_LANDSCAPE else CarouselRecyclerView.CAROUSEL_VIEW_TYPE_PORTRAIT
        val fallback = if (isLandscape) GameAdapter.VIEW_TYPE_CAROUSEL else GameAdapter.VIEW_TYPE_GRID
        return preferences.getInt(key, fallback)
    }

    private fun setCurrentViewType(type: Int) {
        val isLandscape = resources.configuration.orientation == Configuration.ORIENTATION_LANDSCAPE
        val key = if (isLandscape) CarouselRecyclerView.CAROUSEL_VIEW_TYPE_LANDSCAPE else CarouselRecyclerView.CAROUSEL_VIEW_TYPE_PORTRAIT
        preferences.edit { putInt(key, type) }
    }
    override fun onCreateView(
        inflater: LayoutInflater,
        container: ViewGroup?,
        savedInstanceState: Bundle?
    ): View {
        _binding = FragmentGamesBinding.inflate(inflater)
        return binding.root
    }

    @SuppressLint("NotifyDataSetChanged")
    override fun onViewCreated(view: View, savedInstanceState: Bundle?) {
        super.onViewCreated(view, savedInstanceState)
        homeViewModel.setStatusBarShadeVisibility(true)
        mainActivity = requireActivity() as MainActivity

        if (savedInstanceState != null) {
            binding.searchText.setText(savedInstanceState.getString(SEARCH_TEXT))
        }

        gameAdapter = GameAdapter(
            requireActivity() as AppCompatActivity
        )
        unownedAdapter = org.yuzu.yuzu_emu.duo.UnownedCompanionGamesAdapter(requireActivity())
        unownedAdapter.cardSizeProvider = { gameAdapter.cardSize }

        applyGridGamesBinding()

        binding.swipeRefresh.apply {
            (binding.swipeRefresh as? SwipeRefreshLayout)?.setOnRefreshListener {
                gamesViewModel.dualScreen.refreshDualScreenSupport(force = true)
                gamesViewModel.reloadGames(false)
            }
            (binding.swipeRefresh as? SwipeRefreshLayout)?.setProgressBackgroundColorSchemeColor(
                com.google.android.material.color.MaterialColors.getColor(
                    binding.swipeRefresh,
                    com.google.android.material.R.attr.colorPrimary
                )
            )
            (binding.swipeRefresh as? SwipeRefreshLayout)?.setColorSchemeColors(
                com.google.android.material.color.MaterialColors.getColor(
                    binding.swipeRefresh,
                    com.google.android.material.R.attr.colorOnPrimary
                )
            )
            post {
                if (_binding == null) {
                    return@post
                }
                (binding.swipeRefresh as? SwipeRefreshLayout)?.isRefreshing = gamesViewModel.isReloading.value
            }
        }

        gamesViewModel.isReloading.collect(viewLifecycleOwner) {
            (binding.swipeRefresh as? SwipeRefreshLayout)?.isRefreshing = it
            filterAndSearch()
            if (!it && gamesViewModel.games.value.isNotEmpty()) {
                markOpenPakChecksReady()
            }
        }
        gamesViewModel.games.collect(viewLifecycleOwner) {
            setAdapter(it)
        }
        dualScreenFilter.collect(viewLifecycleOwner)
        gamesViewModel.shouldSwapData.collect(
            viewLifecycleOwner,
            resetState = { gamesViewModel.setShouldSwapData(false) }
        ) {
            if (it) {
                setAdapter(gamesViewModel.games.value)
            }
        }
        gamesViewModel.shouldScrollToTop.collect(
            viewLifecycleOwner,
            resetState = { gamesViewModel.setShouldScrollToTop(false) }
        ) { if (it) scrollToTop() }

        gamesViewModel.shouldScrollAfterReload.collect(viewLifecycleOwner) { shouldScroll ->
            if (shouldScroll) {
                pendingPostReloadListSettle = true
                pendingPostReloadListSettleGeneration = gameListSubmitGeneration
                schedulePostReloadListSettle()
                gamesViewModel.setShouldScrollAfterReload(false)
            }
        }

        setupTopView()

        updateButtonsVisibility()

        binding.addDirectory.setOnClickListener {
            getGamesDirectory.launch(Intent(Intent.ACTION_OPEN_DOCUMENT_TREE).data)
        }

        binding.launchQlaunch?.setOnClickListener {
            launchQLaunch()
        }

        setInsets()
    }

    val applyGridGamesBinding = {
        (binding.gridGames as? RecyclerView)?.apply {
            val isLandscape = resources.configuration.orientation == Configuration.ORIENTATION_LANDSCAPE
            val currentViewType = getCurrentViewType()
            val savedViewType = if (isLandscape || currentViewType != GameAdapter.VIEW_TYPE_CAROUSEL) currentViewType else GameAdapter.VIEW_TYPE_GRID

            //This prevents Grid/List views from reusing scaled or otherwise modified ViewHolders left over from the carousel.
            adapter = null
            recycledViewPool.clear()

            gameAdapter.setViewType(savedViewType)
            currentFilter = preferences.getInt(PREF_SORT_TYPE, View.NO_ID)

            // Set the correct layout manager
            layoutManager = when (savedViewType) {
                GameAdapter.VIEW_TYPE_GRID -> {
                    val columns = resources.getInteger(R.integer.game_columns_grid)
                    GridLayoutManager(context, columns)
                }
                GameAdapter.VIEW_TYPE_GRID_COMPACT -> {
                    val columns = resources.getInteger(R.integer.game_columns_grid)
                    GridLayoutManager(context, columns)
                }
                GameAdapter.VIEW_TYPE_LIST -> {
                    val columns = resources.getInteger(R.integer.game_columns_list)
                    GridLayoutManager(context, columns)
                }
                GameAdapter.VIEW_TYPE_CAROUSEL -> {
                    LinearLayoutManager(context, RecyclerView.HORIZONTAL, false)
                }
                else -> throw IllegalArgumentException("Invalid view type: $savedViewType")
            }
            if (savedViewType != GameAdapter.VIEW_TYPE_CAROUSEL) {
                (this as? CarouselRecyclerView)?.setupCarousel(false)
            }
            // Eden Duo: the "not in your library" section follows the games, its header a full
            // row (the carousel has no header and sizes its tiles like the game cards).
            unownedAdapter.setStyle(savedViewType)
            (layoutManager as? GridLayoutManager)?.let { grid ->
                grid.spanSizeLookup = object : GridLayoutManager.SpanSizeLookup() {
                    override fun getSpanSize(position: Int): Int =
                        if (unownedAdapter.isHeader(position - gameAdapter.itemCount)) grid.spanCount else 1
                }
            }
            adapter = ConcatAdapter(gameAdapter, unownedAdapter)
            lastViewType = savedViewType
            filterAndSearch() // Eden Duo: the empty notice depends on the section's visibility.
        }
    }

    override fun onSaveInstanceState(outState: Bundle) {
        super.onSaveInstanceState(outState)
        if (_binding != null) {
            outState.putString(SEARCH_TEXT, binding.searchText.text.toString())
        }
    }

    override fun onPause() {
        super.onPause()
        onlineCountsPolling = false
        onlineCountsHandler.removeCallbacks(onlineCountsPoll)
        if (getCurrentViewType() == GameAdapter.VIEW_TYPE_CAROUSEL) {
            gamesViewModel.lastScrollPosition = (binding.gridGames as? CarouselRecyclerView)?.getClosestChildPosition() ?: 0
        }
    }

    override fun onResume() {
        super.onResume()
        onlineCountsPolling = true
        onlineCountsHandler.removeCallbacks(onlineCountsPoll)
        onlineCountsHandler.post(onlineCountsPoll)
        gamesViewModel.dualScreen.refreshAfterEmulatorImport()
        gamesViewModel.dualScreen.refreshDualScreenSupport()
        if (getCurrentViewType() == GameAdapter.VIEW_TYPE_CAROUSEL) {
            (binding.gridGames as? CarouselRecyclerView)?.setupCarousel(true)
            (binding.gridGames as? CarouselRecyclerView)?.restoreScrollState(gamesViewModel.lastScrollPosition)
        }
    }

    private fun setAdapter(games: List<Game>) {
        filterAndSearch(games)
        if (games.isNotEmpty() && !gamesViewModel.isReloading.value) {
            markOpenPakChecksReady()
        }
    }

    private fun markOpenPakChecksReady() {
        if (openPakChecksReady) return
        openPakChecksReady = true
        if (::gameAdapter.isInitialized) {
            gameAdapter.setLibraryReady(true)
        }
        if (onlineCountsPolling) {
            onlineCountsHandler.removeCallbacks(onlineCountsPoll)
            onlineCountsHandler.post(onlineCountsPoll)
        }
    }

    private fun submitGameList(games: List<Game>) {
        // Eden Duo: the "not in your library" section (hidden while searching).
        val unowned = dualScreenFilter.unowned(
            binding.searchText.text.toString(),
            currentFilter == View.NO_ID || currentFilter == R.id.alphabetical
        )
        dualScreenFilter.updateNotice(
            binding.noticeText,
            games,
            unowned.isNotEmpty()
        )
        val attached = (binding.gridGames as? RecyclerView)?.adapter
        val adapter = gameAdapter.takeIf { attached === it || attached is ConcatAdapter }
        if (adapter == null) {
            unownedAdapter.submit(unowned)
            schedulePostReloadListSettle()
            return
        }

        val submitGeneration = ++gameListSubmitGeneration
        adapter.submitList(games) {
            // The section follows the games: submitted before the (asynchronous) game list
            // commits, it was the only content on open, became the scroll anchor, and the
            // games then landed above it, leaving the library scrolled to the bottom.
            unownedAdapter.submit(unowned)
            if (committedGameListSubmitGeneration < submitGeneration) {
                committedGameListSubmitGeneration = submitGeneration
            }
            schedulePostReloadListSettle()
        }
    }


    private fun schedulePostReloadListSettle() {
        if (!pendingPostReloadListSettle || _binding == null) return

        binding.gridGames.doOnPreDraw {
            if (!pendingPostReloadListSettle || _binding == null) return@doOnPreDraw
            if (committedGameListSubmitGeneration < pendingPostReloadListSettleGeneration) {
                schedulePostReloadListSettle()
                return@doOnPreDraw
            }
            pendingPostReloadListSettle = false

            (binding.gridGames as? CarouselRecyclerView)?.refreshView()
        }
    }
    private fun setupTopView() {
        binding.searchText.doOnTextChanged() { text: CharSequence?, _: Int, _: Int, _: Int ->
            if (text.toString().isNotEmpty()) {
                binding.clearButton.visibility = View.VISIBLE
            } else {
                binding.clearButton.visibility = View.INVISIBLE
            }
            filterAndSearch()
        }

        binding.clearButton.setOnClickListener { binding.searchText.setText("") }
        binding.searchBackground.setOnClickListener { focusSearch() }

        // Setup view button
        binding.viewButton.setOnClickListener { showViewMenu(it) }
        dualScreenFilter.bindButton(binding.dualScreenFilter)

        // Setup filter button
        binding.filterButton.setOnClickListener { view ->
            showFilterMenu(view)
        }

        // Setup settings button
        binding.settingsButton.setOnClickListener { navigateToSettings() }
    }

    private fun navigateToSettings() {
        val navController = findNavController()
        navController.navigate(R.id.action_gamesFragment_to_homeSettingsFragment)
    }

    private fun showViewMenu(anchor: View) {
        val popup = PopupMenu(requireContext(), anchor)
        popup.menuInflater.inflate(R.menu.menu_game_views, popup.menu)
        val isLandscape = resources.configuration.orientation == Configuration.ORIENTATION_LANDSCAPE
        if (!isLandscape) {
            popup.menu.findItem(R.id.view_carousel)?.isVisible = false
        }

        val currentViewType = getCurrentViewType()
        when (currentViewType) {
            GameAdapter.VIEW_TYPE_LIST -> popup.menu.findItem(R.id.view_list).isChecked = true
            GameAdapter.VIEW_TYPE_GRID_COMPACT -> popup.menu.findItem(R.id.view_grid_compact).isChecked = true
            GameAdapter.VIEW_TYPE_GRID -> popup.menu.findItem(R.id.view_grid).isChecked = true
            GameAdapter.VIEW_TYPE_CAROUSEL -> popup.menu.findItem(R.id.view_carousel).isChecked = true
        }

        popup.setOnMenuItemClickListener { item ->
            when (item.itemId) {
                R.id.view_grid -> {
                    if (getCurrentViewType() == GameAdapter.VIEW_TYPE_CAROUSEL) onPause()
                    setCurrentViewType(GameAdapter.VIEW_TYPE_GRID)
                    applyGridGamesBinding()
                    item.isChecked = true
                    true
                }

                R.id.view_grid_compact -> {
                    if (getCurrentViewType() == GameAdapter.VIEW_TYPE_CAROUSEL) onPause()
                    setCurrentViewType(GameAdapter.VIEW_TYPE_GRID_COMPACT)
                    applyGridGamesBinding()
                    item.isChecked = true
                    true
                }

                R.id.view_list -> {
                    if (getCurrentViewType() == GameAdapter.VIEW_TYPE_CAROUSEL) onPause()
                    setCurrentViewType(GameAdapter.VIEW_TYPE_LIST)
                    applyGridGamesBinding()
                    item.isChecked = true
                    true
                }

                R.id.view_carousel -> {
                    if (!item.isChecked || getCurrentViewType() != GameAdapter.VIEW_TYPE_CAROUSEL) {
                        setCurrentViewType(GameAdapter.VIEW_TYPE_CAROUSEL)
                        applyGridGamesBinding()
                        item.isChecked = true
                        onResume()
                    }
                    true
                }

                else -> false
            }
        }

        popup.show()
    }

    private fun showFilterMenu(anchor: View) {
        val popup = PopupMenu(requireContext(), anchor)
        popup.menuInflater.inflate(R.menu.menu_game_filters, popup.menu)
        dualScreenFilter.addMenuItem(popup.menu)

        // Set checked state based on current filter
        when (currentFilter) {
            R.id.alphabetical -> popup.menu.findItem(R.id.alphabetical).isChecked = true
            R.id.filter_recently_played -> popup.menu.findItem(R.id.filter_recently_played).isChecked =
                true

            R.id.filter_recently_added -> popup.menu.findItem(R.id.filter_recently_added).isChecked =
                true
        }

        popup.setOnMenuItemClickListener { item ->
            if (dualScreenFilter.onMenuItem(item)) return@setOnMenuItemClickListener true
            currentFilter = item.itemId
            preferences.edit { putInt(PREF_SORT_TYPE, currentFilter) }
            filterAndSearch()
            true
        }

        popup.show()
    }

    // Track current filter
    private var currentFilter = View.NO_ID

    // Eden Duo: dual-screen games filter, badges and empty notice (DualScreenGameFilter).
    private val dualScreenFilter = org.yuzu.yuzu_emu.duo.DualScreenGameFilter(
        preferences, { gamesViewModel }, { gameAdapter }, { filterAndSearch() })

    private fun filterAndSearch(allGames: List<Game> = gamesViewModel.games.value) {
        val baseList = dualScreenFilter.filter(allGames)
        val filteredList: List<Game> = when (currentFilter) {
            R.id.alphabetical -> baseList.sortedBy { it.title }
            R.id.filter_recently_played -> {
                baseList.filter {
                    val lastPlayedTime = preferences.getLong(it.keyLastPlayedTime, 0L)
                    lastPlayedTime > (System.currentTimeMillis() - 24 * 60 * 60 * 1000)
                }.sortedByDescending { preferences.getLong(it.keyLastPlayedTime, 0L) }
            }
            R.id.filter_recently_added -> {
                baseList.filter {
                    val addedTime = preferences.getLong(it.keyAddedToLibraryTime, 0L)
                    addedTime > (System.currentTimeMillis() - 24 * 60 * 60 * 1000)
                }.sortedByDescending { preferences.getLong(it.keyAddedToLibraryTime, 0L) }
            }
            else -> baseList
        }

        val searchTerm = binding.searchText.text.toString().lowercase(Locale.getDefault())
        if (searchTerm.isEmpty()) {
            submitGameList(filteredList)
            gamesViewModel.setFilteredGames(filteredList)
            return
        }

        val searchAlgorithm = if (searchTerm.length > 1) Jaccard(2) else JaroWinkler()
        val sortedList = filteredList.mapNotNull { game ->
            val title = game.title.lowercase(Locale.getDefault())
            val score = searchAlgorithm.similarity(searchTerm, title)
            if (score > 0.03) {
                ScoredGame(score, game)
            } else {
                null
            }
        }.sortedByDescending { it.score }.map { it.item }

        submitGameList(sortedList)
        gamesViewModel.setFilteredGames(sortedList)
    }

    private inner class ScoredGame(val score: Double, val item: Game)

    private fun focusSearch() {
        binding.searchText.requestFocus()
        val imm = requireActivity()
            .getSystemService(Context.INPUT_METHOD_SERVICE) as InputMethodManager?
        imm?.showSoftInput(binding.searchText, InputMethodManager.SHOW_IMPLICIT)
    }

    override fun onDestroyView() {
        super.onDestroyView()
        _binding = null
    }

    private fun scrollToTop() {
        if (_binding != null) {
            (binding.gridGames as? CarouselRecyclerView)?.smoothScrollToPosition(0)
        }
    }

    private fun launchQLaunch() {
        try {
            val appletPath = NativeLibrary.getAppletLaunchPath(AppletInfo.QLaunch.entryId)
            if (appletPath.isEmpty()) {
                Toast.makeText(
                    requireContext(),
                    R.string.applets_error_applet,
                    Toast.LENGTH_SHORT
                ).show()
                return
            }

            NativeLibrary.setCurrentAppletId(AppletInfo.QLaunch.appletId)

            val qlaunchGame = Game(
                title = getString(R.string.qlaunch_applet),
                path = appletPath
            )

            val action = HomeNavigationDirections.actionGlobalEmulationActivity(qlaunchGame)
            findNavController().navigate(action)
        } catch (e: Exception) {
            Toast.makeText(
                requireContext(),
                "Failed to launch QLaunch: ${e.message}",
                Toast.LENGTH_SHORT
            ).show()
        }
    }

    private fun updateButtonsVisibility() {
        val showQLaunch = BooleanSetting.ENABLE_QLAUNCH_BUTTON.getBoolean()
        val showFolder = BooleanSetting.ENABLE_FOLDER_BUTTON.getBoolean()
        val isFirmwareAvailable = NativeLibrary.isFirmwareAvailable()

        val shouldShowQLaunch = showQLaunch && isFirmwareAvailable
        binding.launchQlaunch.visibility = if (shouldShowQLaunch) View.VISIBLE else View.GONE

        binding.addDirectory.visibility = if (showFolder) View.VISIBLE else View.GONE
    }

    private fun setInsets() =
        ViewCompat.setOnApplyWindowInsetsListener(
            binding.root
        ) { _: View, windowInsets: WindowInsetsCompat ->
            val barInsets = windowInsets.getInsets(WindowInsetsCompat.Type.systemBars())
            val cutoutInsets = windowInsets.getInsets(WindowInsetsCompat.Type.displayCutout())
            val spacingNavigation = resources.getDimensionPixelSize(R.dimen.spacing_navigation)
            resources.getDimensionPixelSize(R.dimen.spacing_navigation_rail)

            (binding.swipeRefresh as? SwipeRefreshLayout)?.setProgressViewEndTarget(
                false,
                barInsets.top + resources.getDimensionPixelSize(R.dimen.spacing_refresh_end)
            )

            val leftInset = barInsets.left + cutoutInsets.left
            val rightInset = barInsets.right + cutoutInsets.right
            val topInset = maxOf(barInsets.top, cutoutInsets.top)

            val mlpSwipe = binding.swipeRefresh.layoutParams as ViewGroup.MarginLayoutParams
            mlpSwipe.leftMargin = leftInset
            mlpSwipe.rightMargin = rightInset
            binding.swipeRefresh.layoutParams = mlpSwipe

            val mlpHeader = binding.header.layoutParams as ViewGroup.MarginLayoutParams

            // Store original margins only once
            if (originalHeaderTopMargin == null) {
                originalHeaderTopMargin = mlpHeader.topMargin
                originalHeaderRightMargin = mlpHeader.rightMargin
                originalHeaderLeftMargin = mlpHeader.leftMargin
            }

            // Always set margin as original + insets
            mlpHeader.leftMargin = (originalHeaderLeftMargin ?: 0) + leftInset
            mlpHeader.rightMargin = (originalHeaderRightMargin ?: 0) + rightInset
            mlpHeader.topMargin = (originalHeaderTopMargin ?: 0) + topInset + resources.getDimensionPixelSize(
                R.dimen.spacing_med
            )
            binding.header.layoutParams = mlpHeader

            binding.noticeText.updatePadding(bottom = spacingNavigation)

            binding.gridGames.updatePadding(
                top = resources.getDimensionPixelSize(R.dimen.spacing_med)
            )

            val mlpFab = binding.addDirectory.layoutParams as ViewGroup.MarginLayoutParams
            val fabPadding = resources.getDimensionPixelSize(R.dimen.spacing_large)
            mlpFab.leftMargin = leftInset + fabPadding
            mlpFab.bottomMargin = barInsets.bottom + fabPadding
            mlpFab.rightMargin = rightInset + fabPadding
            binding.addDirectory.layoutParams = mlpFab

            binding.launchQlaunch?.let { qlaunchButton ->
                val mlpQLaunch = qlaunchButton.layoutParams as ViewGroup.MarginLayoutParams
                mlpQLaunch.leftMargin = leftInset + fabPadding
                mlpQLaunch.bottomMargin = barInsets.bottom + fabPadding
                qlaunchButton.layoutParams = mlpQLaunch
            }

            windowInsets
        }
}
