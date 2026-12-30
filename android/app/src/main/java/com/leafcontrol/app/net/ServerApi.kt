package com.leafcontrol.app.net

import android.content.Context
import com.leafcontrol.app.data.Charge
import com.leafcontrol.app.data.LeafState
import com.leafcontrol.app.data.Settings
import com.leafcontrol.app.data.Trip
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import okhttp3.MediaType.Companion.toMediaType
import okhttp3.OkHttpClient
import okhttp3.Request
import okhttp3.RequestBody.Companion.toRequestBody
import org.json.JSONArray
import org.json.JSONObject
import java.net.HttpURLConnection
import java.util.concurrent.TimeUnit

/**
 * LeafControl server (the same address the PWA uses). The phone talks to the
 * server, the server talks to the board, so the app works from any network.
 *
 * Auth is a normal account session: POST /api/auth/login returns the
 * leaf_session cookie, which we keep in SharedPreferences and send as a Cookie
 * header on every request.
 */
object ServerApi {
    internal fun sampleTimestampMs(epoch: Long, age: Long, nowMs: Long): Long = when {
        epoch > 0L -> epoch * 1000L
        age >= 0L -> (nowMs - age * 1000L).coerceAtLeast(0L)
        else -> 0L
    }

    internal fun samplesPath(from: Long, to: Long, device: Int): String =
        "/api/samples?from=$from&to=$to" + if (device > 0) "&device=$device" else ""

    private val client = OkHttpClient.Builder()
        .connectTimeout(8, TimeUnit.SECONDS)
        .readTimeout(15, TimeUnit.SECONDS)
        .callTimeout(20, TimeUnit.SECONDS)
        .followRedirects(true)
        .build()

    private val jsonType = "application/json".toMediaType()

    @Volatile
    private var loggingIn = false

    fun configured(): Boolean =
        Settings.serverUrl.isNotBlank() && Settings.serverUser.isNotBlank() && Settings.serverPass.isNotEmpty()

    private fun base(): String = Settings.serverUrl.trim().trimEnd('/')

    private fun cookieHeader(): String {
        val parts = ArrayList<String>()
        if (Settings.serverCookie.isNotEmpty()) parts += Settings.serverCookie
        if (Settings.serverDevice > 0) parts += "leaf_dev=" + Settings.serverDevice
        return parts.joinToString("; ")
    }

    private fun request(path: String, method: String = "GET", body: String? = null): Request {
        val b = Request.Builder().url(base() + path)
        val cookie = cookieHeader()
        if (cookie.isNotEmpty()) b.header("Cookie", cookie)
        b.header("Accept", "application/json")
        if (body != null) b.method(method, body.toRequestBody(jsonType))
        else if (method == "GET") b.get()
        else b.method(method, "".toRequestBody(null))
        return b.build()
    }

    private fun saveCookie(context: Context, raw: String) {
        // "leaf_session=...; Path=/; HttpOnly; SameSite=Lax" -> "leaf_session=..."
        val first = raw.split(";").firstOrNull()?.trim().orEmpty()
        if (first.startsWith("leaf_session=")) Settings.serverCookie = first
    }

    /** Logs in and remembers the session cookie. */
    fun login(context: Context, force: Boolean = false): Boolean {
        if (!configured()) return false
        if (!force && Settings.serverCookie.isNotEmpty() && Settings.serverCookieTs > 0 &&
            System.currentTimeMillis() - Settings.serverCookieTs < 3L * 24 * 3600 * 1000
        ) {
            return true
        }
        if (loggingIn) return false
        loggingIn = true
        try {
            val payload = JSONObject()
                .put("username", Settings.serverUser.trim())
                .put("password", Settings.serverPass)
                .toString()
            val req = Request.Builder()
                .url(base() + "/api/auth/login")
                .post(payload.toRequestBody(jsonType))
                .header("Content-Type", "application/json")
                .build()
            client.newCall(req).execute().use { r ->
                val cookie = r.header("Set-Cookie")
                if (r.isSuccessful && cookie != null) {
                    saveCookie(context, cookie)
                    Settings.serverCookieTs = System.currentTimeMillis()
                    return true
                }
                return false
            }
        } catch (_: Exception) {
            return false
        } finally {
            loggingIn = false
        }
    }

    /** GET helper with one silent re-login on 401. */
    private fun get(context: Context, path: String): String? {
        try {
            client.newCall(request(path)).execute().use { r ->
                if (r.code == 401) {
                    Settings.serverCookie = ""
                    if (!login(context, force = true)) return null
                    client.newCall(request(path)).execute().use { r2 ->
                        return if (r2.isSuccessful) r2.body?.string() else null
                    }
                }
                return if (r.isSuccessful) r.body?.string() else null
            }
        } catch (_: Exception) {
            return null
        }
    }

    suspend fun statistics(context: Context): JSONObject? = withContext(Dispatchers.IO) {
        if (!configured()) return@withContext null
        if (Settings.serverCookie.isEmpty() && !login(context)) return@withContext null
        val path = "/api/stats?days=90" +
            if (Settings.serverDevice > 0) "&device=${Settings.serverDevice}" else ""
        get(context, path)?.let { runCatching { JSONObject(it) }.getOrNull() }
    }

    suspend fun scheduleClimate(context: Context, atSeconds: Long, minutes: Int): Boolean =
        withContext(Dispatchers.IO) {
            if (!configured() || minutes !in 5..60) return@withContext false
            if (Settings.serverCookie.isEmpty() && !login(context)) return@withContext false
            val body = JSONObject().put("at", atSeconds).put("minutes", minutes)
            if (Settings.serverDevice > 0) body.put("device", Settings.serverDevice)
            runCatching {
                client.newCall(request("/api/sched", "POST", body.toString())).execute().use {
                    it.isSuccessful
                }
            }.getOrDefault(false)
        }

    suspend fun climateSchedules(context: Context): JSONArray? = withContext(Dispatchers.IO) {
        if (!configured()) return@withContext null
        if (Settings.serverCookie.isEmpty() && !login(context)) return@withContext null
        get(context, "/api/sched" + if (Settings.serverDevice > 0) "?device=${Settings.serverDevice}" else "")
            ?.let { runCatching { JSONObject(it).optJSONArray("schedules") }.getOrNull() }
    }

    suspend fun cancelClimateSchedule(context: Context, id: Long): Boolean = withContext(Dispatchers.IO) {
        if (!configured() || id <= 0) return@withContext false
        if (Settings.serverCookie.isEmpty() && !login(context)) return@withContext false
        val body = JSONObject().put("id", id)
        if (Settings.serverDevice > 0) body.put("device", Settings.serverDevice)
        runCatching {
            client.newCall(request("/api/sched/cancel", "POST", body.toString())).execute().use { it.isSuccessful }
        }.getOrDefault(false)
    }

    suspend fun status(context: Context): LeafState? = withContext(Dispatchers.IO) {
        if (!configured()) return@withContext null
        if (Settings.serverCookie.isEmpty() && !login(context)) return@withContext null
        val body = get(context, "/api/status") ?: return@withContext null
        try {
            val o = JSONObject(body)
            val online = o.optBoolean("online", true)
            // epoch is the server's last actual telemetry timestamp, not the
            // time the phone polled /api/status. Keep offline data visibly stale.
            val epoch = o.optLong("epoch", 0L)
            val age = o.optLong("age", -1L)
            val sampleMs = sampleTimestampMs(epoch, age, System.currentTimeMillis())
            LeafState(
                soc = o.optDouble("soc", -1.0),
                range = o.optInt("irange", -1),
                charging = o.optBoolean("charging", false) || o.optInt("charging", 0) == 1,
                charger = o.optString("charger", ""),
                hvac = o.optBoolean("hvac", false) || o.optInt("hvac", 0) == 1,
                power = o.optDouble("power", 0.0),
                voltage = o.optDouble("v", -1.0),
                current = o.optDouble("i", 0.0),
                batteryTemp = o.optDouble("btemp", -99.0),
                cabin = o.optDouble("cabin", -99.0),
                ambient = o.optDouble("amb", -99.0),
                odometer = o.optInt("odo", 0),
                soh = o.optInt("soh", -1),
                gids = o.optInt("gids", -1),
                cellDelta = o.optInt("cdelta", -1),
                locked = o.optInt("lock", -1),
                lights = o.optInt("lights", 0) == 1,
                on = o.optInt("on", -1),
                setpoint = o.optDouble("setpoint", -1.0),
                fan = o.optInt("fan", -1),
                heat = o.optInt("heat", 0) == 1,
                cool = o.optInt("cool", 0) == 1,
                vent = o.optInt("vent", -1),
                hvacTimer = o.optInt("hvac_timer", 0),
                seq = o.optInt("seq", 0) == 1,
                locking = o.optBoolean("locking", false) || o.optInt("locking", 0) == 1,
                packValid = o.optBoolean("pack", false) || o.optInt("pack", 0) == 1,
                vin = o.optString("vin", ""),
                fw = o.optString("fw", ""),
                fwDesc = o.optString("fw_desc", ""),
                board = o.optString("device_name", o.optString("board", "")),
                modem = o.optString("modem", ""),
                epoch = epoch,
                tariffDay = o.optDouble("tariff_day", 0.0),
                tariffNight = o.optDouble("tariff_night", 0.0),
                nightFrom = o.optInt("night_from", 0),
                nightTo = o.optInt("night_to", 7),
                lastUpdateMs = sampleMs,
                connected = online,
                transport = "server",
            )
        } catch (_: Exception) {
            null
        }
    }

    data class DeviceRef(
        val id: Int,
        val login: String,
        val name: String,
        val online: Boolean,
        val fw: String,
        val lastSeen: Long,
    )

    /** Список машин аккаунта. */
    suspend fun devices(context: Context): List<DeviceRef> = withContext(Dispatchers.IO) {
        val body = get(context, "/api/devices") ?: return@withContext emptyList()
        try {
            val arr = JSONObject(body).optJSONArray("devices") ?: JSONArray()
            val out = ArrayList<DeviceRef>(arr.length())
            for (i in 0 until arr.length()) {
                val o = arr.getJSONObject(i)
                out += DeviceRef(
                    id = o.optInt("id", 0),
                    login = o.optString("login", ""),
                    name = o.optString("name", ""),
                    online = o.optBoolean("online", false),
                    fw = o.optString("fw", ""),
                    lastSeen = o.optLong("last_seen", 0L),
                )
            }
            out
        } catch (_: Exception) {
            emptyList()
        }
    }

    /** Выбирает машину и запоминает её в настройках. */
    suspend fun selectDevice(context: Context, id: Int): Boolean = withContext(Dispatchers.IO) {
        Settings.serverDevice = id
        status(context) != null
    }


    data class SamplePoint(
        val ts: Long,
        val kw: Double?,
        val soc: Double?,
        val batt: Double?,
        val spd: Double?,
    )

    /** Точки телеметрии за интервал (для графиков поездок и зарядок). */
    suspend fun samples(context: Context, from: Long, to: Long): List<SamplePoint> =
        withContext(Dispatchers.IO) {
            if (to <= from) return@withContext emptyList()
            val body = get(context, samplesPath(from, to, Settings.serverDevice)) ?: return@withContext emptyList()
            try {
                val arr = JSONObject(body).optJSONArray("points") ?: JSONArray()
                val out = ArrayList<SamplePoint>(arr.length())
                for (i in 0 until arr.length()) {
                    val o = arr.getJSONObject(i)
                    out += SamplePoint(
                        ts = o.optLong("ts", 0L),
                        kw = if (o.has("kw") && !o.isNull("kw")) o.optDouble("kw") else null,
                        soc = if (o.has("soc") && !o.isNull("soc")) o.optDouble("soc") else null,
                        batt = if (o.has("batt") && !o.isNull("batt")) o.optDouble("batt") else null,
                        spd = if (o.has("spd") && !o.isNull("spd")) o.optDouble("spd") else null,
                    )
                }
                out
            } catch (_: Exception) {
                emptyList()
            }
        }

    /** Sends a command through the server: /lock, /unlock, /hvac_on?... */
    suspend fun command(context: Context, path: String): Boolean = withContext(Dispatchers.IO) {
        if (!configured()) return@withContext false
        if (Settings.serverCookie.isEmpty() && !login(context)) return@withContext false
        try {
            client.newCall(request(path, method = "POST")).execute().use { r ->
                if (r.code == 401) {
                    Settings.serverCookie = ""
                    if (!login(context, force = true)) return@withContext false
                    client.newCall(request(path, method = "POST")).execute().use { r2 ->
                        return@withContext r2.isSuccessful
                    }
                }
                return@withContext r.isSuccessful
            }
        } catch (_: Exception) {
            false
        }
    }

    private fun parseTrips(body: String, source: String): List<Trip> {
        return try {
            val arr = JSONArray(body)
            val out = ArrayList<Trip>(arr.length())
            for (i in 0 until arr.length()) {
                val o = arr.getJSONObject(i)
                out += Trip(
                    startMs = o.optLong("s", 0) * 1000L,
                    endMs = o.optLong("e", 0) * 1000L,
                    distKm = o.optDouble("k", 0.0),
                    energyWh = o.optDouble("w", 0.0),
                    whDay = o.optDouble("wd", 0.0),
                    whNight = o.optDouble("wn", 0.0),
                    startSoc = o.optInt("s0", -1).takeIf { it >= 0 },
                    endSoc = o.optInt("s1", -1).takeIf { it >= 0 },
                    source = source,
                    reason = if (o.optString("kind") == "climate") "climate" else o.optString("r", ""),
                )
            }
            out
        } catch (_: Exception) {
            emptyList()
        }
    }

    suspend fun trips(context: Context): List<Trip> = withContext(Dispatchers.IO) {
        val body = get(context, "/api/trips") ?: return@withContext emptyList()
        parseTrips(body, "server")
    }

    suspend fun climate(context: Context): List<Trip> = withContext(Dispatchers.IO) {
        val body = get(context, "/api/climate") ?: return@withContext emptyList()
        parseTrips(body, "server")
    }

    suspend fun charges(context: Context): List<Charge> = withContext(Dispatchers.IO) {
        val body = get(context, "/api/charges") ?: return@withContext emptyList()
        try {
            val arr = JSONArray(body)
            val out = ArrayList<Charge>(arr.length())
            for (i in 0 until arr.length()) {
                val o = arr.getJSONObject(i)
                out += Charge(
                    startMs = o.optLong("s", 0) * 1000L,
                    endMs = o.optLong("e", 0) * 1000L,
                    energyWh = o.optDouble("w", 0.0),
                    whDay = o.optDouble("wd", 0.0),
                    whNight = o.optDouble("wn", 0.0),
                    startSoc = o.optInt("s0", -1).takeIf { it >= 0 },
                    endSoc = o.optInt("s1", -1).takeIf { it >= 0 },
                    source = "server",
                    reason = o.optString("r", ""),
                )
            }
            out
        } catch (_: Exception) {
            emptyList()
        }
    }

    private fun post(context: Context, path: String, body: String): String? {
        try {
            client.newCall(request(path, "POST", body)).execute().use { r ->
                if (r.code == 401) {
                    Settings.serverCookie = ""
                    if (!login(context, force = true)) return null
                    client.newCall(request(path, "POST", body)).execute().use { r2 ->
                        return if (r2.isSuccessful) r2.body?.string() else null
                    }
                }
                return if (r.isSuccessful) r.body?.string() else null
            }
        } catch (_: Exception) {
            return null
        }
    }

    /** Clear markers from the server, used to suppress resurrected local rows. */
    suspend fun historyClears(context: Context): Map<String, Long> = withContext(Dispatchers.IO) {
        if (!configured()) return@withContext emptyMap()
        if (Settings.serverCookie.isEmpty() && !login(context)) return@withContext emptyMap()
        val path = "/api/history-state" +
            if (Settings.serverDevice > 0) "?device=${Settings.serverDevice}" else ""
        val body = get(context, path) ?: return@withContext emptyMap()
        val obj = runCatching { JSONObject(body).optJSONObject("clears") }.getOrNull()
            ?: return@withContext emptyMap()
        val out = HashMap<String, Long>()
        val keys = obj.keys()
        while (keys.hasNext()) {
            val key = keys.next()
            out[key] = obj.optLong(key, 0L)
        }
        out
    }

    /** Clear server history and queue the matching clear command for the board. */
    suspend fun clearHistory(context: Context, charges: Boolean): Long? =
        clearHistoryScope(context, if (charges) "charges" else "trips")

    suspend fun clearHistoryScope(context: Context, scope: String): Long? = withContext(Dispatchers.IO) {
        if (!configured()) return@withContext null
        if (Settings.serverCookie.isEmpty() && !login(context)) return@withContext null
        val body = JSONObject().put("scope", scope)
        if (Settings.serverDevice > 0) body.put("device", Settings.serverDevice)
        val resp = post(context, "/api/history/clear", body.toString()) ?: return@withContext null
        val ts = runCatching { JSONObject(resp).optLong("cleared_at", 0L) }.getOrDefault(0L)
        if (ts > 0L) ts else null
    }

    /** A session recorded on the phone joins the shared board/server history. */
    suspend fun putSession(
        context: Context,
        kind: String,
        startMs: Long,
        endMs: Long,
        distanceKm: Double,
        energyWh: Double,
        socStart: Int?,
        socEnd: Int?,
    ): Boolean = withContext(Dispatchers.IO) {
        if (!configured()) return@withContext false
        val started = startMs / 1000L
        val cutoff = if (kind == "charge") Settings.historyClearCharge
                     else maxOf(Settings.historyClearTrip, Settings.historyClearCharge)
        if (started <= cutoff) return@withContext true
        if (Settings.serverCookie.isEmpty() && !login(context)) return@withContext false
        val body = JSONObject()
            .put("kind", kind)
            .put("started_at", started)
            .put("ended_at", endMs / 1000L)
            .put("duration_s", maxOf(0L, (endMs - startMs) / 1000L))
            .put("distance_km", distanceKm)
            .put("energy_kwh", energyWh / 1000.0)
            .put("soc_start", socStart ?: -1)
            .put("soc_end", socEnd ?: -1)
        // The server multiplies legacy phone uploads by 1000 (an old build sent
        // watts in the kWh field). This build sends true kWh, so mark the body:
        // put_session only applies the legacy fix when "energy_units" is absent.
        body.put("energy_units", "wh_normalized")
        if (Settings.serverDevice > 0) body.put("device", Settings.serverDevice)
        post(context, "/api/session", body.toString()) != null
    }

    /** Login check for the settings screen: returns a short status text. */
    suspend fun probe(context: Context): String = withContext(Dispatchers.IO) {
        if (!configured()) return@withContext "не задан адрес или логин"
        Settings.serverCookie = ""
        if (!login(context, force = true)) return@withContext "сервер не принял логин или пароль"
        val body = get(context, "/api/devices")
        if (body == null) return@withContext "вошли, но сервер не отдал список плат"
        try {
            val arr = JSONObject(body).optJSONArray("devices") ?: JSONArray()
            if (arr.length() == 0) return@withContext "вход выполнен, плат нет"
            val d = arr.getJSONObject(0)
            val online = d.optBoolean("online", false)
            return@withContext "вход выполнен · " + (d.optString("name", d.optString("login", "плата"))) +
                (if (online) " на связи" else " не на связи")
        } catch (_: Exception) {
            "вход выполнен"
        }
    }

    /**
     * Excel-книга истории с сервера — тот же файл, что кнопка «Скачать Excel»
     * в PWA. Генерация на сервере, телефон только забирает байты.
     */
    suspend fun exportExcel(context: Context, days: Int = 90): ByteArray? =
        withContext(Dispatchers.IO) {
            if (!configured()) return@withContext null
            val slow = client.newBuilder()
                .readTimeout(120, TimeUnit.SECONDS)
                .callTimeout(180, TimeUnit.SECONDS)
                .build()
            val path = "/api/export/xlsx?days=" + days
            fun call() = try {
                slow.newCall(request(path)).execute()
            } catch (_: Exception) {
                null
            }
            var r = call() ?: return@withContext null
            r.use { first ->
                if (first.code == 401 || first.code == 403) {
                    Settings.serverCookie = ""
                    if (!login(context, force = true)) return@withContext null
                    val r2 = call() ?: return@withContext null
                    r2.use { return@withContext if (it.isSuccessful) it.body?.bytes() else null }
                }
                return@withContext if (first.isSuccessful) first.body?.bytes() else null
            }
        }

    /** Настройки платы, сохранённые на сервере (режим «Сервер»). */
    suspend fun boardConfig(context: Context): JSONObject? = withContext(Dispatchers.IO) {
        val body = get(context, "/api/config") ?: return@withContext null
        val root = try {
            JSONObject(body)
        } catch (_: Exception) {
            return@withContext null
        }
        val cfg = root.optJSONObject("config") ?: JSONObject()
        val out = JSONObject(cfg.toString())
        // Ключи сервера -> ключи, которыми пользуется экран настроек.
        out.put("charge_limit_pct", cfg.optInt("charge_limit", 0))
        out.put("locking_enabled", cfg.optInt("locking", 0) == 1)
        out.put("sleep_enable", cfg.optInt("sleep", 0) == 1)
        out.put("sleep_after_h", cfg.optInt("sleep_after", 24))
        out.put("wake_fast_min", cfg.optInt("wake_fast", 5))
        out.put("wake_slow_min", cfg.optInt("wake_slow", 15))
        out.put("modem_enable", cfg.optInt("modem", 0) == 1)
        out.put("modem800_apn", cfg.optString("apn"))
        out.put("modem800_user", cfg.optString("apn_user"))
        out.put("fw", root.optString("fw"))
        out.put("board", "через сервер")
        out
    }

    /** Отправляет настройки на плату командами set_config через сервер. */
    suspend fun saveBoardConfig(context: Context, board: JSONObject): Boolean =
        withContext(Dispatchers.IO) {
            val pairs = listOf(
                "remote_mode" to board.optInt("remote_mode", 1),
                "charge_limit" to board.optInt("charge_limit_pct", 0),
                "locking" to (if (board.optBoolean("locking_enabled")) 1 else 0),
                "sleep" to (if (board.optBoolean("sleep_enable")) 1 else 0),
                "sleep_after" to (board.optString("sleep_after_h").toIntOrNull() ?: 24),
                "wake_fast" to (board.optString("wake_fast_min").toIntOrNull() ?: 5),
                "wake_slow" to (board.optString("wake_slow_min").toIntOrNull() ?: 15),
                "modem" to (if (board.optBoolean("modem_enable")) 1 else 0),
                "apn" to board.optString("modem800_apn"),
                "apn_user" to board.optString("modem800_user"),
                "host_name" to board.optString("host_name"),
            )
            for ((k, v) in pairs) {
                if (!postConfig(context, k, v)) return@withContext false
            }
            val pass = board.optString("modem800_pass")
            if (pass.isNotEmpty() && !postConfig(context, "apn_pass", pass)) return@withContext false
            true
        }

    private fun postConfig(context: Context, key: String, value: Any): Boolean {
        val payload = JSONObject().put("key", key).put("value", value).toString()
        return try {
            client.newCall(request("/api/config", "POST", payload)).execute().use { it.isSuccessful }
        } catch (_: Exception) {
            false
        }
    }
}
