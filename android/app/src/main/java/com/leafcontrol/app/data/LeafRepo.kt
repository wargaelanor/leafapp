package com.leafcontrol.app.data

import android.content.Context
import com.leafcontrol.app.net.LocalApi
import com.leafcontrol.app.net.ServerApi
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.withContext
import java.time.Instant
import java.time.ZoneId
import kotlin.math.abs

object LeafRepo {
    val state = MutableStateFlow(LeafState())
    val trips = MutableStateFlow<List<Trip>>(emptyList())
    val charges = MutableStateFlow<List<Charge>>(emptyList())
    val monitorText = MutableStateFlow("Мониторинг выключен")

    /** Result of the last command attempt; consumed once by the UI. */
    val commandResult = MutableSharedFlow<String>(extraBufferCapacity = 4)

    /**
     * Duration the climate was last armed with, minutes. Lives outside the
     * composition so the countdown ring keeps its scale across screen
     * navigation and activity recreation (a composition-local total was
     * re-derived from the CURRENT remaining and the ring jumped back to
     * full whenever the user left the screen).
     */
    @Volatile
    var climateTotalMin: Int = 0

    private var appContext: Context? = null
    private var lastCacheMs = 0L

    fun init(context: Context) {
        appContext = context.applicationContext
        StateCache.load(context)?.let { cached ->
            if (state.value.lastUpdateMs == 0L) state.value = cached
        }
    }

    private fun cache(s: LeafState) {
        val ctx = appContext ?: return
        val now = System.currentTimeMillis()
        if (now - lastCacheMs < 4000L) return
        lastCacheMs = now
        StateCache.save(ctx, s)
    }

    fun setLocal(s: LeafState) {
        val previous = state.value
        // A server may answer while its board has not yet produced telemetry.
        // Do not replace a newer snapshot with an empty/older offline record.
        if (s.transport == "server" && !s.connected &&
            previous.transport == "server" && previous.board == s.board &&
            previous.lastUpdateMs > s.lastUpdateMs
        ) {
            val stale = previous.copy(connected = false)
            state.value = stale
            cache(stale)
            return
        }
        val sameDevice = s.transport == previous.transport &&
            (s.transport != "server" || s.board == previous.board)
        val merged = s.copy(
            soc = s.soc.takeIf { it >= 0 } ?: previous.soc.takeIf { sameDevice } ?: -1.0,
            range = s.range.takeIf { it >= 0 } ?: previous.range.takeIf { sameDevice } ?: -1,
            odometer = s.odometer.takeIf { it > 0 } ?: previous.odometer.takeIf { sameDevice } ?: 0,
            soh = s.soh.takeIf { it >= 0 } ?: previous.soh.takeIf { sameDevice } ?: -1,
        )
        state.value = merged
        cache(merged)
    }

    fun setDisconnected(transport: String) {
        state.update { it.copy(connected = false, transport = transport) }
        cache(state.value)
    }

    /** Apply clears made on the server before any history is read back. */
    suspend fun applyRemoteClears(context: Context) {
        val clears = ServerApi.historyClears(context)
        if (clears.isEmpty()) return
        val tripClear = clears["trip"] ?: 0L
        val climateClear = clears["climate"] ?: 0L
        val chargeClear = clears["charge"] ?: 0L
        var changed = false
        withContext(Dispatchers.IO) {
            if (tripClear > Settings.historyClearTrip) {
                HistoryDb.clearTrips()
                Settings.historyClearTrip = tripClear
                changed = true
            }
            if (climateClear > Settings.historyClearClimate) {
                HistoryDb.clearClimate()
                Settings.historyClearClimate = climateClear
                changed = true
            }
            if (chargeClear > Settings.historyClearCharge) {
                HistoryDb.clearCharges()
                Settings.historyClearCharge = chargeClear
                changed = true
            }
        }
        if (changed) loadHistory()
    }

    private fun tripAfterClear(t: Trip): Boolean {
        val started = t.startMs / 1000L
        val clear = if (t.reason == "climate") Settings.historyClearClimate else Settings.historyClearTrip
        return started > clear
    }

    private fun chargeAfterClear(c: Charge): Boolean =
        c.startMs / 1000L > Settings.historyClearCharge

    suspend fun refreshHistory(context: Context) {
        applyRemoteClears(context)
        val server = Settings.mode == "server" ||
            (Settings.mode == "auto" && state.value.transport == "server")
        val local = if (server) ServerApi.status(context) else LocalApi.status(context)
        if (local != null) setLocal(local)
        val t = (if (server) ServerApi.trips(context) else LocalApi.trips(context))
            .filter { it.reason != "climate" }
            .filter { tripAfterClear(it) }
        val cl = (if (server) ServerApi.climate(context) else LocalApi.climate(context))
            .filter { tripAfterClear(it) }
        val c = (if (server) ServerApi.charges(context) else LocalApi.charges(context))
            .filter { chargeAfterClear(it) }
        if (t.isNotEmpty() || c.isNotEmpty() || cl.isNotEmpty()) {
            withContext(Dispatchers.IO) {
                t.forEach { HistoryDb.upsertTrip(it) }
                cl.forEach { HistoryDb.upsertTrip(it.copy(reason = "climate")) }
                c.forEach { HistoryDb.upsertCharge(it) }
            }
            if (server) {
                // The server hides rows it merged (duplicates). Cached copies
                // must go with them, otherwise one drive shows up twice.
                val windows = (t + cl).map { it.startMs to it.endMs }
                val chargeWindows = c.map { it.startMs to it.endMs }
                withContext(Dispatchers.IO) {
                    HistoryDb.pruneStaleServer(windows, chargeWindows)
                }
            }
        }
        loadHistory()
    }

    suspend fun loadHistory() {
        val t = withContext(Dispatchers.IO) { HistoryDb.trips() }
        val c = withContext(Dispatchers.IO) { HistoryDb.charges() }
        trips.value = t
        charges.value = c
    }

    suspend fun clearHistory(context: Context, charges: Boolean) {
        clearHistoryScope(context, if (charges) "charges" else "trips")
    }

    suspend fun clearHistoryScope(context: Context, scope: String) {
        val kind = when (scope) { "charges" -> "charge"; "climate" -> "climate"; else -> "trip" }
        withContext(Dispatchers.IO) { HistoryDb.clearAll(kind) }
        try { com.leafcontrol.app.net.LocalApi.clearHistoryScope(context, scope) } catch (_: Exception) {}
        try { com.leafcontrol.app.net.ServerApi.clearHistoryScope(context, scope) } catch (_: Exception) {}
        loadHistory()
    }

    /**
     * Remove one trip (or charge) the user marked as a duplicate/junk by
     * long-pressing it. The tombstone keeps a later sync from restoring it.
     */
    suspend fun deleteTrip(t: Trip) {
        withContext(Dispatchers.IO) { HistoryDb.deleteTrip(t) }
        loadHistory()
    }

    suspend fun deleteCharge(c: Charge) {
        withContext(Dispatchers.IO) { HistoryDb.deleteCharge(c) }
        loadHistory()
    }

    suspend fun chartSamples(context: Context, from: Long, to: Long): List<ServerApi.SamplePoint> {
        if (to <= from) return emptyList()
        val device = "${Settings.serverUrl}|${Settings.serverDevice}"
        val cached = withContext(Dispatchers.IO) { HistoryDb.samples(device, from, to) }
        if (Settings.mode == "local") return cached
        // A previously empty chart range may have been cached while the board
        // was offline. Retry it so delayed telemetry can appear later.
        if (cached.isNotEmpty() &&
            withContext(Dispatchers.IO) { HistoryDb.hasSampleRange(device, from, to) }) return cached
        val downloaded = ServerApi.samples(context, from, to)
        if (downloaded.isNotEmpty()) {
            withContext(Dispatchers.IO) { HistoryDb.saveSamples(device, from, to, downloaded) }
            return downloaded
        }
        return cached
    }

    suspend fun commandLocal(context: Context, path: String): Boolean =
        LocalApi.command(context, path)

    fun recordCost(whDay: Double, whNight: Double, energyWh: Double): Double {
        val day = state.value.tariffDay.takeIf { it > 0.0 } ?: Settings.tariffDay
        val night = state.value.tariffNight.takeIf { it > 0.0 } ?: Settings.tariffNight
        if (day <= 0.0 && night <= 0.0) return 0.0
        val d = if (whDay > 0.0 || whNight > 0.0) whDay else energyWh
        val n = if (whDay > 0.0 || whNight > 0.0) whNight else 0.0
        return d / 1000.0 * day + n / 1000.0 * night
    }

    fun cost(t: Trip): Double = recordCost(t.whDay, t.whNight, t.energyWh)
    fun cost(c: Charge): Double = recordCost(c.whDay, c.whNight, c.energyWh)

    fun isNight(epochMs: Long): Boolean {
        val h = Instant.ofEpochMilli(epochMs).atZone(ZoneId.systemDefault()).hour
        val from = state.value.nightFrom.takeIf { it in 0..23 } ?: Settings.nightFrom
        val to = state.value.nightTo.takeIf { it in 0..23 } ?: Settings.nightTo
        if (from == to) return false
        return if (from < to) h >= from && h < to else h >= from || h < to
    }

    fun tripPer100(t: Trip): Double? =
        if (t.distKm > 0.5) t.energyWh / 1000.0 / t.distKm * 100.0 else null

    fun fmtDuration(ms: Long): String {
        val sec = abs(ms) / 1000
        val h = sec / 3600
        val m = (sec % 3600) / 60
        return when {
            h > 0 -> "$h ч $m мин"
            m > 0 -> "$m мин"
            else -> "$sec с"
        }
    }
}
