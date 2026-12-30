package com.leafcontrol.app.data

import android.content.ContentValues
import android.content.Context
import android.database.sqlite.SQLiteDatabase
import android.database.sqlite.SQLiteOpenHelper

data class Trip(
    val startMs: Long,
    val endMs: Long,
    val distKm: Double,
    val energyWh: Double,
    val whDay: Double,
    val whNight: Double,
    val startSoc: Int?,
    val endSoc: Int?,
    val source: String,
    val reason: String,
)

data class Charge(
    val startMs: Long,
    val endMs: Long,
    val energyWh: Double,
    val whDay: Double,
    val whNight: Double,
    val startSoc: Int?,
    val endSoc: Int?,
    val source: String,
    val reason: String,
)

private const val DB_VERSION = 7

// A phone-recorded session and the board's own record of the same session
// start within a minute of each other; these windows are deliberately loose.
private const val DEDUPE_START_MS = 10 * 60_000L
private const val PRUNE_MATCH_MS = 2 * 60_000L
private const val DEDUPE_END_MS = 15 * 60_000L

object HistoryDb {
    private lateinit var helper: DB

    fun init(context: Context) {
        if (!::helper.isInitialized) helper = DB(context.applicationContext)
    }

    private class DB(context: Context) : SQLiteOpenHelper(context, "leaf_history.db", null, DB_VERSION) {
        override fun onCreate(db: SQLiteDatabase) {
            db.execSQL(
                """CREATE TABLE IF NOT EXISTS trips(
                    start_ms INTEGER PRIMARY KEY,
                    end_ms INTEGER NOT NULL,
                    dist_km REAL NOT NULL,
                    energy_wh REAL NOT NULL,
                    wh_day REAL NOT NULL,
                    wh_night REAL NOT NULL,
                    start_soc INTEGER,
                    end_soc INTEGER,
                    source TEXT NOT NULL,
                    reason TEXT NOT NULL
                )"""
            )
            db.execSQL(
                """CREATE TABLE IF NOT EXISTS charges(
                    start_ms INTEGER PRIMARY KEY,
                    end_ms INTEGER NOT NULL,
                    energy_wh REAL NOT NULL,
                    wh_day REAL NOT NULL,
                    wh_night REAL NOT NULL,
                    start_soc INTEGER,
                    end_soc INTEGER,
                    source TEXT NOT NULL,
                    reason TEXT NOT NULL
                )"""
            )
            db.execSQL("CREATE INDEX IF NOT EXISTS idx_trips_source ON trips(source)")
            db.execSQL("CREATE INDEX IF NOT EXISTS idx_charges_source ON charges(source)")
            createSamples(db)
            createSampleRanges(db)
            createTombstones(db)
        }

        /**
         * Records the user explicitly deleted. A plain row delete is not enough:
         * the next sync would re-insert the same session from the server or the
         * board. The tombstone makes the deletion stick until the user clears all
         * history. Keyed by the exact session, so it never blocks a later trip.
         */
        private fun createTombstones(db: SQLiteDatabase) {
            db.execSQL("""CREATE TABLE IF NOT EXISTS deleted_sessions(
                kind TEXT NOT NULL,
                start_ms INTEGER NOT NULL,
                end_ms INTEGER NOT NULL,
                PRIMARY KEY(kind, start_ms, end_ms)
            )""")
        }

        private fun createSamples(db: SQLiteDatabase) {
            db.execSQL("""CREATE TABLE IF NOT EXISTS chart_samples(
                device TEXT NOT NULL, ts INTEGER NOT NULL, kw REAL, soc REAL, batt REAL, spd REAL,
                PRIMARY KEY(device, ts))""")
        }

        private fun createSampleRanges(db: SQLiteDatabase) {
            db.execSQL("""CREATE TABLE IF NOT EXISTS chart_sample_ranges(
                device TEXT NOT NULL, from_ts INTEGER NOT NULL, to_ts INTEGER NOT NULL,
                PRIMARY KEY(device, from_ts, to_ts))""")
        }

        override fun onUpgrade(db: SQLiteDatabase, oldVersion: Int, newVersion: Int) {
            // Additive migrations only: user history must survive app updates.
            if (oldVersion < 2) {
                db.execSQL("CREATE INDEX IF NOT EXISTS idx_trips_source ON trips(source)")
                db.execSQL("CREATE INDEX IF NOT EXISTS idx_charges_source ON charges(source)")
            }
            if (oldVersion < 3) createSamples(db)
            if (oldVersion < 4) createSampleRanges(db)
            if (oldVersion < 5) createTombstones(db)
            if (oldVersion < 6) {
                // The board briefly reports charging after every drive; older
                // builds stored that as 0 kWh "charges". Phone trip copies
                // started at the first movement, often >10 min after the
                // board's READY-on stamp, so the old window dedupe kept both.
                db.execSQL(
                    "DELETE FROM charges WHERE source='phone' AND energy_wh < 20 AND " +
                        "(start_soc IS NULL OR end_soc IS NULL OR end_soc <= start_soc)"
                )
                val phoneTrips = ArrayList<Pair<Long, Long>>()
                db.rawQuery(
                    "SELECT start_ms, end_ms FROM trips WHERE source='phone'", null,
                ).use { c -> while (c.moveToNext()) phoneTrips.add(c.getLong(0) to c.getLong(1)) }
                for ((ps, pe) in phoneTrips) {
                    db.rawQuery(
                        "SELECT 1 FROM trips WHERE source IN('board','server') " +
                            "AND (reason IS NULL OR reason<>'climate') " +
                            "AND end_ms > ? AND start_ms < ? " +
                            "AND MIN(?, end_ms) - MAX(?, start_ms) >= (? - ?) / 2 LIMIT 1",
                        arrayOf(
                            ps.toString(), pe.toString(), pe.toString(),
                            ps.toString(), pe.toString(), ps.toString(),
                        ),
                    ).use { if (it.moveToFirst()) db.delete(
                        "trips", "source='phone' AND start_ms=? AND end_ms=?",
                        arrayOf(ps.toString(), pe.toString()),
                    ) }
                }
            }
            if (oldVersion < 7) {
                // The recorder integrated kilowatts over hours but stored the
                // result in the watt-hour fields: every phone-recorded session
                // understates energy by 1000x. Scale the phone rows once;
                // server/board rows already hold real watt-hours.
                db.execSQL(
                    "UPDATE trips SET energy_wh=energy_wh*1000, wh_day=wh_day*1000, " +
                        "wh_night=wh_night*1000 WHERE source='phone'"
                )
                db.execSQL(
                    "UPDATE charges SET energy_wh=energy_wh*1000, wh_day=wh_day*1000, " +
                        "wh_night=wh_night*1000 WHERE source='phone'"
                )
            }
            // Future schema changes: ALTER TABLE ... ADD COLUMN here.
        }

        override fun onDowngrade(db: SQLiteDatabase, oldVersion: Int, newVersion: Int) {
            // Never drop history when an older build meets a newer database.
        }
    }

    fun saveSamples(device: String, from: Long, to: Long, points: List<com.leafcontrol.app.net.ServerApi.SamplePoint>) {
        val db = helper.writableDatabase
        db.beginTransaction()
        try {
            points.forEach { p ->
                val values = ContentValues().apply {
                    put("device", device); put("ts", p.ts)
                    put("kw", p.kw); put("soc", p.soc); put("batt", p.batt); put("spd", p.spd)
                }
                db.insertWithOnConflict("chart_samples", null, values, SQLiteDatabase.CONFLICT_REPLACE)
            }
            val range = ContentValues().apply {
                put("device", device); put("from_ts", from); put("to_ts", to)
            }
            db.insertWithOnConflict("chart_sample_ranges", null, range, SQLiteDatabase.CONFLICT_IGNORE)
            db.setTransactionSuccessful()
        } finally { db.endTransaction() }
    }

    fun hasSampleRange(device: String, from: Long, to: Long): Boolean {
        helper.readableDatabase.rawQuery(
            "SELECT 1 FROM chart_sample_ranges WHERE device=? AND from_ts<=? AND to_ts>=? LIMIT 1",
            arrayOf(device, from.toString(), to.toString()),
        ).use { return it.moveToFirst() }
    }

    fun samples(device: String, from: Long, to: Long): List<com.leafcontrol.app.net.ServerApi.SamplePoint> {
        val out = mutableListOf<com.leafcontrol.app.net.ServerApi.SamplePoint>()
        helper.readableDatabase.rawQuery(
            "SELECT ts,kw,soc,batt,spd FROM chart_samples WHERE device=? AND ts BETWEEN ? AND ? ORDER BY ts",
            arrayOf(device, from.toString(), to.toString())
        ).use { c ->
            while (c.moveToNext()) {
                fun value(i: Int): Double? = if (c.isNull(i)) null else c.getDouble(i)
                out.add(com.leafcontrol.app.net.ServerApi.SamplePoint(c.getLong(0), value(1), value(2), value(3), value(4)))
            }
        }
        return out
    }

    fun upsertTrip(t: Trip) {
        val db = helper.writableDatabase
        db.beginTransaction()
        try {
            val isClimate = t.reason == "climate"
            val kind = if (isClimate) "climate" else "trip"
            val kindFilter = if (isClimate) "reason='climate'" else "(reason IS NULL OR reason<>'climate')"
            // The user deleted this exact session: never let a sync re-add it.
            if (isDeleted(db, kind, t.startMs, t.endMs)) {
                db.setTransactionSuccessful()
                return
            }
            // Плата пишет ту же поездку сама, а сервер ещё и переписывает
            // start/end при слиянии дублей, поэтому PK start_ms не совпадает:
            // без удаления чужих копий одна поездка хранилась и считалась
            // два-три раза. Приоритет: server > board > phone.
            val rank = when (t.source) { "server" -> 2; "board" -> 1; else -> 0 }
            if (rank == 1 && overlapping(db, "trips", "'server'", t.startMs, t.endMs, kindFilter)) {
                db.setTransactionSuccessful()
                return
            }
            if (rank > 0) {
                val losers = if (rank == 2) "'phone','board'" else "'phone'"
                db.delete(
                    "trips",
                    "source IN ($losers) AND $kindFilter AND ABS(start_ms - ?) <= $DEDUPE_START_MS " +
                        "AND ABS(end_ms - ?) <= $DEDUPE_END_MS",
                    arrayOf(t.startMs.toString(), t.endMs.toString()),
                )
                // The same canonical event can arrive again with shifted bounds
                // after a server-side repair; the PK would keep both copies.
                if (rank == 2) db.delete(
                    "trips",
                    "source='server' AND $kindFilter AND ABS(start_ms - ?) <= $PRUNE_MATCH_MS " +
                        "AND ABS(end_ms - ?) <= $DEDUPE_END_MS",
                    arrayOf(t.startMs.toString(), t.endMs.toString()),
                )
                // The board starts a trip at READY-on, the phone only at the
                // first odometer tick: the same drive can start >10 min apart,
                // so the window above misses the phone copy.
                dropPhoneOverlaps(db, "trips", kindFilter, t.startMs, t.endMs)
            }
            db.insertWithOnConflict("trips", null, tripValues(t), SQLiteDatabase.CONFLICT_REPLACE)
            db.setTransactionSuccessful()
        } finally {
            db.endTransaction()
        }
    }

    fun upsertCharge(c: Charge) {
        val db = helper.writableDatabase
        db.beginTransaction()
        try {
            if (isDeleted(db, "charge", c.startMs, c.endMs)) {
                db.setTransactionSuccessful()
                return
            }
            val rank = when (c.source) { "server" -> 2; "board" -> 1; else -> 0 }
            if (rank == 1 && overlapping(db, "charges", "'server'", c.startMs, c.endMs)) {
                db.setTransactionSuccessful()
                return
            }
            if (rank > 0) {
                val losers = if (rank == 2) "'phone','board'" else "'phone'"
                db.delete(
                    "charges",
                    "source IN ($losers) AND ABS(start_ms - ?) <= $DEDUPE_START_MS " +
                        "AND ABS(end_ms - ?) <= $DEDUPE_END_MS",
                    arrayOf(c.startMs.toString(), c.endMs.toString()),
                )
                if (rank == 2) db.delete(
                    "charges",
                    "source='server' AND ABS(start_ms - ?) <= $PRUNE_MATCH_MS " +
                        "AND ABS(end_ms - ?) <= $DEDUPE_END_MS",
                    arrayOf(c.startMs.toString(), c.endMs.toString()),
                )
                dropPhoneOverlaps(db, "charges", null, c.startMs, c.endMs)
            }
            db.insertWithOnConflict("charges", null, chargeValues(c), SQLiteDatabase.CONFLICT_REPLACE)
            db.setTransactionSuccessful()
        } finally {
            db.endTransaction()
        }
    }

    /**
     * Drop cached server rows that the server stopped returning (e.g. a trip
     * the server later merged into the board record). Rows recorded by the
     * phone or the board directly are never touched, and a kept row must
     * overlap one of the fresh records within the normal dedupe window.
     */
    fun pruneStaleServer(
        tripWindows: List<Pair<Long, Long>>,
        chargeWindows: List<Pair<Long, Long>>,
    ) {
        val db = helper.writableDatabase
        db.beginTransaction()
        try {
            fun prune(table: String, fresh: List<Pair<Long, Long>>) {
                val keep = StringBuilder()
                val args = ArrayList<String>()
                for ((start, end) in fresh) {
                    if (keep.isNotEmpty()) keep.append(" OR ")
                    // Exact identity: the server row we cached is what the
                    // server returned. Anything else (a hidden merged
                    // fragment, an admin-corrected copy) must go.
                    keep.append("(ABS(start_ms - ?) <= $PRUNE_MATCH_MS AND ABS(end_ms - ?) <= $DEDUPE_END_MS)")
                    args += start.toString(); args += end.toString()
                }
                if (keep.isEmpty()) return
                db.delete(table, "source='server' AND NOT ($keep)", args.toTypedArray())
            }
            prune("trips", tripWindows)
            prune("charges", chargeWindows)
            db.setTransactionSuccessful()
        } finally {
            db.endTransaction()
        }
    }

    /** Delete one trip/climate record and remember the deletion so a sync cannot restore it. */
    fun deleteTrip(t: Trip): Int =
        deleteSession(if (t.reason == "climate") "climate" else "trip", t.startMs, t.endMs)

    /** Delete one charge and remember the deletion so a sync cannot restore it. */
    fun deleteCharge(c: Charge): Int = deleteSession("charge", c.startMs, c.endMs)

    private fun deleteSession(kind: String, startMs: Long, endMs: Long): Int {
        val db = helper.writableDatabase
        db.beginTransaction()
        try {
            val table = if (kind == "trip") "trips" else "charges"
            val removed = db.delete(
                table,
                "start_ms = ? AND end_ms = ?",
                arrayOf(startMs.toString(), endMs.toString()),
            )
            db.insertWithOnConflict(
                "deleted_sessions", null,
                ContentValues().apply {
                    put("kind", kind)
                    put("start_ms", startMs)
                    put("end_ms", endMs)
                },
                SQLiteDatabase.CONFLICT_IGNORE,
            )
            db.setTransactionSuccessful()
            return removed
        } finally {
            db.endTransaction()
        }
    }

    private fun isDeleted(db: SQLiteDatabase, kind: String, startMs: Long, endMs: Long): Boolean =
        db.rawQuery(
            "SELECT 1 FROM deleted_sessions WHERE kind=? AND start_ms=? AND end_ms=? LIMIT 1",
            arrayOf(kind, startMs.toString(), endMs.toString()),
        ).use { it.moveToFirst() }

    /** True when the board already stored a matching trip (MQTT duplicates). */
    fun hasBoardTripNear(startMs: Long, endMs: Long): Boolean = hasBoardNear("trips", startMs, endMs)

    fun hasBoardChargeNear(startMs: Long, endMs: Long): Boolean = hasBoardNear("charges", startMs, endMs)

    private fun hasBoardNear(table: String, startMs: Long, endMs: Long): Boolean =
        overlapping(helper.readableDatabase, table, "'board','server'", startMs, endMs)

    private fun overlapping(
        db: SQLiteDatabase,
        table: String,
        sources: String,
        startMs: Long,
        endMs: Long,
        kindFilter: String? = null,
    ): Boolean = db.rawQuery(
        "SELECT 1 FROM $table WHERE source IN ($sources) " +
            (if (kindFilter == null) "" else "AND $kindFilter ") +
            "AND ABS(start_ms - ?) <= $DEDUPE_START_MS AND ABS(end_ms - ?) <= $DEDUPE_END_MS LIMIT 1",
        arrayOf(startMs.toString(), endMs.toString()),
    ).use { it.moveToFirst() }

    /**
     * Remove phone rows that cover the same event as an authoritative
     * (board/server) record: at least half of the phone row's time span
     * overlaps it. Phone-only rows (the board slept through a real drive)
     * never overlap and are kept.
     */
    private fun dropPhoneOverlaps(
        db: SQLiteDatabase,
        table: String,
        kindFilter: String?,
        startMs: Long,
        endMs: Long,
    ) {
        val sel = StringBuilder("SELECT start_ms, end_ms FROM $table WHERE source='phone'")
        if (kindFilter != null) sel.append(" AND $kindFilter")
        val doomed = ArrayList<Pair<Long, Long>>()
        db.rawQuery(sel.toString(), null).use { c ->
            while (c.moveToNext()) {
                val ps = c.getLong(0)
                val pe = c.getLong(1)
                val overlap = minOf(pe, endMs) - maxOf(ps, startMs)
                if (overlap > 0 && overlap * 2 >= (pe - ps)) doomed.add(ps to pe)
            }
        }
        for ((ps, pe) in doomed) {
            db.delete(
                table,
                "source='phone' AND start_ms=? AND end_ms=?",
                arrayOf(ps.toString(), pe.toString()),
            )
        }
    }

    private fun tripValues(t: Trip) = ContentValues().apply {
        put("start_ms", t.startMs)
        put("end_ms", t.endMs)
        put("dist_km", t.distKm)
        put("energy_wh", t.energyWh)
        put("wh_day", t.whDay)
        put("wh_night", t.whNight)
        put("start_soc", t.startSoc)
        put("end_soc", t.endSoc)
        put("source", t.source)
        put("reason", t.reason)
    }

    private fun chargeValues(c: Charge) = ContentValues().apply {
        put("start_ms", c.startMs)
        put("end_ms", c.endMs)
        put("energy_wh", c.energyWh)
        put("wh_day", c.whDay)
        put("wh_night", c.whNight)
        put("start_soc", c.startSoc)
        put("end_soc", c.endSoc)
        put("source", c.source)
        put("reason", c.reason)
    }

    fun trips(): List<Trip> {
        val out = ArrayList<Trip>()
        helper.readableDatabase.rawQuery("SELECT * FROM trips ORDER BY start_ms DESC", null).use { c ->
            while (c.moveToNext()) {
                out += Trip(
                    startMs = c.getLong(0),
                    endMs = c.getLong(1),
                    distKm = c.getDouble(2),
                    energyWh = c.getDouble(3),
                    whDay = c.getDouble(4),
                    whNight = c.getDouble(5),
                    startSoc = if (c.isNull(6)) null else c.getInt(6),
                    endSoc = if (c.isNull(7)) null else c.getInt(7),
                    source = c.getString(8),
                    reason = c.getString(9),
                )
            }
        }
        return out
    }

    fun charges(): List<Charge> {
        val out = ArrayList<Charge>()
        helper.readableDatabase.rawQuery("SELECT * FROM charges ORDER BY start_ms DESC", null).use { c ->
            while (c.moveToNext()) {
                out += Charge(
                    startMs = c.getLong(0),
                    endMs = c.getLong(1),
                    energyWh = c.getDouble(2),
                    whDay = c.getDouble(3),
                    whNight = c.getDouble(4),
                    startSoc = if (c.isNull(5)) null else c.getInt(5),
                    endSoc = if (c.isNull(6)) null else c.getInt(6),
                    source = c.getString(7),
                    reason = c.getString(8),
                )
            }
        }
        return out
    }

    fun clearTrips() {
        val db = helper.writableDatabase
        db.delete("trips", "reason IS NULL OR reason <> ?", arrayOf("climate"))
        db.delete("deleted_sessions", "kind=?", arrayOf("trip"))
    }

    fun clearClimate() {
        val db = helper.writableDatabase
        db.delete("trips", "reason=?", arrayOf("climate"))
        db.delete("deleted_sessions", "kind=?", arrayOf("climate"))
    }

    fun clearAll(kind: String) {
        when (kind) {
            "charge", "charges" -> clearCharges()
            "climate" -> clearClimate()
            "trip", "trips" -> clearTrips()
            "all" -> {
                val db = helper.writableDatabase
                db.delete("trips", null, null)
                db.delete("charges", null, null)
                db.delete("deleted_sessions", null, null)
            }
            else -> clearTrips()
        }
    }

    fun clearCharges() {
        val db = helper.writableDatabase
        db.delete("charges", null, null)
        db.delete("deleted_sessions", "kind=?", arrayOf("charge"))
    }
}
