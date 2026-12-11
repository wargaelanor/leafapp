#include "configRegistry.h"
#include "canLogger.h"
#include "configuration.h"
#include "wifiNets.h"
#include "serverApi.h"
#include "tripLog.h"
#include "simTraffic.h"

// Applying a radio setting from the network task is unsafe: the web handlers own
// the interface state and run in loop(). cfgApply() marks a pending radio change
// through this hook, and LeafControl.ino performs it on its next pass.
static volatile bool sRadioPending = false;
bool cfgRadioPending() { return sRadioPending; }
void cfgRadioClear() { sRadioPending = false; }
static void cfgMarkRadio() { sRadioPending = true; }

// ------------------------------------------------------------------ helpers

static bool cfgTruthy(const char* t) {
  if (!t) return false;
  return strcmp(t, "0") != 0 && strcmp(t, "false") != 0 && strcmp(t, "off") != 0 &&
         strcmp(t, "") != 0;
}

// One place that quotes a value, so a name containing a quote can never break
// the whole settings payload (a single malformed row used to blank every field).
static void cfgJson(String& out, const char* s) {
  out += '"';
  for (const char* p = s ? s : ""; *p; p++) {
    unsigned char c = (unsigned char)*p;
    if (c == '"' || c == '\\') { out += '\\'; out += (char)c; }
    else if (c == '\n') out += "\\n";
    else if (c == '\r') out += "\\r";
    else if (c == '\t') out += "\\t";
    else if (c >= 0x20) out += (char)c;
  }
  out += '"';
}

static void cfgNum(String& out, long v) {
  char b[16];
  snprintf(b, sizeof(b), "%ld", v);
  out += b;
}

// ------------------------------------------------------------------ accessors
//
// Each setting has a read function (appends a JSON value token) and a write
// function (applies dequoted text). They are defined together with their table
// row's meaning so the two cannot drift apart.

// --- connection / mode
static void rRemote(String& o) { cfgNum(o, (long)getRemoteTransport()); }
static bool wRemote(const char* t) {
  // An enum, not a flag: 0 = local only, non-zero = through the server.
  RemoteTransport m = atoi(t ? t : "0") ? RemoteTransport::SERVER : RemoteTransport::LOCAL;
  if (setRemoteTransport(m) != ConfigStatus::OK) return false;
  // Server mode implies the light page; leaving them independent used to show a
  // board in server mode still loading the full UI.
  setUiLite(m == RemoteTransport::SERVER);
  cfgMarkRadio();
  return true;
}
static void rLite(String& o) { o += getUiLite() ? "true" : "false"; }
static bool wLite(const char* t) { return setUiLite(cfgTruthy(t)) == ConfigStatus::OK; }

static void rBase(String& o) { cfgJson(o, serverApiBase()); }
static bool wBase(const char* t) {
  if (!t || !*t) return true;  // empty is not "erase the server address"
  String s = String(t);
  while (s.endsWith("/")) s.remove(s.length() - 1);
  serverApiSetBase(s.c_str());
  return true;
}
static void rHost(String& o) { cfgJson(o, getHostName()); }
static bool wHost(const char* t) {
  if (!t || !*t) return true;
  bool ok = setHostName(t) == ConfigStatus::OK;
  if (ok) cfgMarkRadio();  // mDNS/NBNS must re-bind to the new name
  return ok;
}

// --- Wi-Fi: the three legacy slots are the first three entries of the saved
// list. An empty SSID leaves the entry alone; clearing a profile is done on the
// board's own page, not from a half-filled server form.
static void rSsid0(String& o) { cfgJson(o, wifiNetsSsid(0)); }
static bool wSsid0(const char* t) {
  if (!t || !*t) return true;
  bool ok = wifiNetsSetSsid(0, t) && wifiNetsSave();
  if (ok) cfgMarkRadio();
  return ok;
}
static void rPass0(String& o) { o += strlen(wifiNetsPass(0)) ? "true" : "false"; }
static bool wPass0(const char* t) {
  if (!t || !*t) return true;
  return wifiNetsSetPass(0, t) && wifiNetsSave();
}
static void rSsid1(String& o) { cfgJson(o, wifiNetsSsid(1)); }
static bool wSsid1(const char* t) {
  if (!t || !*t) return true;
  return wifiNetsSetSsid(1, t) && wifiNetsSave();
}
static void rPass1(String& o) { o += strlen(wifiNetsPass(1)) ? "true" : "false"; }
static bool wPass1(const char* t) {
  if (!t || !*t) return true;
  return wifiNetsSetPass(1, t) && wifiNetsSave();
}
static void rSsid2(String& o) { cfgJson(o, wifiNetsSsid(2)); }
static bool wSsid2(const char* t) {
  if (!t || !*t) return true;
  return wifiNetsSetSsid(2, t) && wifiNetsSave();
}
static void rPass2(String& o) { o += strlen(wifiNetsPass(2)) ? "true" : "false"; }
static bool wPass2(const char* t) {
  if (!t || !*t) return true;
  return wifiNetsSetPass(2, t) && wifiNetsSave();
}
static void rApSsid(String& o) { cfgJson(o, getApSSID()); }
static bool wApSsid(const char* t) {
  bool ok = setApSSID(t ? t : "") == ConfigStatus::OK;
  if (ok) cfgMarkRadio();
  return ok;
}
static void rApPass(String& o) { o += strlen(getApPassword()) ? "true" : "false"; }
static bool wApPass(const char* t) {
  if (!t || !*t) return true;
  bool ok = setApPassword(t) == ConfigStatus::OK;
  if (ok) cfgMarkRadio();
  return ok;
}

// --- power
static void rSleep(String& o) { o += getSleepEnabled() ? "true" : "false"; }
static bool wSleep(const char* t) { return setSleepEnabled(cfgTruthy(t)) == ConfigStatus::OK; }
static void rSleepAfter(String& o) { cfgNum(o, getSleepAfterHours()); }
static bool wSleepAfter(const char* t) {
  int v = atoi(t);
  return v >= 1 && v <= 168 && setSleepAfterHours(v) == ConfigStatus::OK;
}
static void rWakeFast(String& o) { cfgNum(o, getWakeFastMinutes()); }
static bool wWakeFast(const char* t) {
  int v = atoi(t);
  return v >= 1 && v <= 1440 && setWakeFastMinutes(v) == ConfigStatus::OK;
}
static void rWakeSlow(String& o) { cfgNum(o, getWakeSlowMinutes()); }
static bool wWakeSlow(const char* t) {
  int v = atoi(t);
  return v >= 1 && v <= 1440 && setWakeSlowMinutes(v) == ConfigStatus::OK;
}
// The NVS value is seconds; the setting is edited in hours.
static void rTz(String& o) { cfgNum(o, getTzOffset() / 3600); }
static bool wTz(const char* t) {
  int h = atoi(t);
  return h >= -14 && h <= 14 && setTzOffset(h * 3600) == ConfigStatus::OK;
}

// --- vehicle / charging
static void rProfile(String& o) { cfgNum(o, getVehicleProfile()); }
static bool wProfile(const char* t) {
  int v = atoi(t);
  if (v < 0 || v > 2) return false;
  setVehicleProfile(v);
  return true;
}
// 0 = off, otherwise only 70..95 is safe; the rule lives here, not in the caller.
static void rCharge(String& o) { cfgNum(o, getChargeLimitPct()); }
static bool wCharge(const char* t) {
  int v = atoi(t);
  return (v == 0 || (v >= 70 && v <= 95)) && setChargeLimitPct(v) == ConfigStatus::OK;
}
static void rClimate(String& o) { cfgNum(o, getClimateMinutes()); }
static bool wClimate(const char* t) {
  int v = atoi(t);
  if (v != 5 && v != 10 && v != 15 && v != 20 && v != 30) return false;
  return setClimateMinutes(v) == ConfigStatus::OK;
}
static void rCell(String& o) { cfgNum(o, getCellReportMode()); }
static bool wCell(const char* t) {
  int v = atoi(t);
  return (v == 0 || v == 1) && setCellReportMode(v) == ConfigStatus::OK;
}

// --- tariff (one NVS record written element at a time)
static void rTariffDay(String& o) {
  char b[16];
  snprintf(b, sizeof(b), "%.2f", tripLogTariffDay());
  o += b;
}
static bool wTariffDay(const char* t) {
  tripLogSetTariff(atof(t), tripLogTariffNight(), tripLogNightFrom(), tripLogNightTo());
  return true;
}
static void rTariffNight(String& o) {
  char b[16];
  snprintf(b, sizeof(b), "%.2f", tripLogTariffNight());
  o += b;
}
static bool wTariffNight(const char* t) {
  tripLogSetTariff(tripLogTariffDay(), atof(t), tripLogNightFrom(), tripLogNightTo());
  return true;
}
static void rNightFrom(String& o) { cfgNum(o, tripLogNightFrom()); }
static bool wNightFrom(const char* t) {
  int v = atoi(t);
  if (v < 0 || v > 23) return false;
  tripLogSetTariff(tripLogTariffDay(), tripLogTariffNight(), (uint8_t)v, tripLogNightTo());
  return true;
}
static void rNightTo(String& o) { cfgNum(o, tripLogNightTo()); }
static bool wNightTo(const char* t) {
  int v = atoi(t);
  if (v < 0 || v > 23) return false;
  tripLogSetTariff(tripLogTariffDay(), tripLogTariffNight(), tripLogNightFrom(), (uint8_t)v);
  return true;
}

// --- modem / SIM
static void rModem(String& o) { o += getModemEnable() ? "true" : "false"; }
static bool wModem(const char* t) { return setModemEnable(cfgTruthy(t)) == ConfigStatus::OK; }
static void rModemType(String& o) { cfgNum(o, getModemType()); }
static bool wModemType(const char* t) {
  int v = atoi(t);
  return (v == 0 || v == 1) && setModemType(v) == ConfigStatus::OK;
}
static void rPwrkey(String& o) { cfgNum(o, getModemPwrKey()); }
static bool wPwrkey(const char* t) {
  int v = atoi(t);
  return v >= 0 && v <= 48 && setModemPwrKey(v) == ConfigStatus::OK;
}
static void r800Apn(String& o) { cfgJson(o, getModem800Apn()); }
static bool w800Apn(const char* t) {
  if (!t || !*t) return true;
  return setModem800Apn(t) == ConfigStatus::OK;
}
static void r800User(String& o) { cfgJson(o, getModem800User()); }
static bool w800User(const char* t) {
  if (!t || !*t) return true;
  return setModem800User(t) == ConfigStatus::OK;
}
static void r800Pass(String& o) { o += strlen(getModem800Pass()) ? "true" : "false"; }
static bool w800Pass(const char* t) {
  if (!t || !*t) return true;
  return setModem800Pass(t) == ConfigStatus::OK;
}
static void r7670Apn(String& o) { cfgJson(o, getModem7670Apn()); }
static bool w7670Apn(const char* t) {
  if (!t || !*t) return true;
  return setModem7670Apn(t) == ConfigStatus::OK;
}
static void r7670User(String& o) { cfgJson(o, getModem7670User()); }
static bool w7670User(const char* t) {
  if (!t || !*t) return true;
  return setModem7670User(t) == ConfigStatus::OK;
}
static void r7670Pass(String& o) { o += strlen(getModem7670Pass()) ? "true" : "false"; }
static bool w7670Pass(const char* t) {
  if (!t || !*t) return true;
  return setModem7670Pass(t) == ConfigStatus::OK;
}
static void r7670Gps(String& o) { o += getModem7670Gps() ? "true" : "false"; }
static bool w7670Gps(const char* t) { return setModem7670Gps(cfgTruthy(t)) == ConfigStatus::OK; }
static void rSimLimit(String& o) { cfgNum(o, getSimTrafficLimitMb()); }
static bool wSimLimit(const char* t) {
  int v = atoi(t);
  if (v < 0 || v > 10240) return false;
  bool ok = setSimTrafficLimitMb(v) == ConfigStatus::OK;
  if (ok) simTrafficRefresh();
  return ok;
}
static void rCallEn(String& o) { o += getModemCallEnabled() ? "true" : "false"; }
static bool wCallEn(const char* t) { return setModemCallEnabled(cfgTruthy(t)) == ConfigStatus::OK; }
static void rCall1(String& o) { cfgJson(o, getModemCallNumber(0)); }
static bool wCall1(const char* t) { return setModemCallNumber(0, t ? t : "") == ConfigStatus::OK; }
static void rCall2(String& o) { cfgJson(o, getModemCallNumber(1)); }
static bool wCall2(const char* t) { return setModemCallNumber(1, t ? t : "") == ConfigStatus::OK; }
static void rCall3(String& o) { cfgJson(o, getModemCallNumber(2)); }
static bool wCall3(const char* t) { return setModemCallNumber(2, t ? t : "") == ConfigStatus::OK; }
static void rCall4(String& o) { cfgJson(o, getModemCallNumber(3)); }
static bool wCall4(const char* t) { return setModemCallNumber(3, t ? t : "") == ConfigStatus::OK; }
static void rCall5(String& o) { cfgJson(o, getModemCallNumber(4)); }
static bool wCall5(const char* t) { return setModemCallNumber(4, t ? t : "") == ConfigStatus::OK; }

// --- diagnostics / safety
static void rLocking(String& o) { o += getLockingEnabled() ? "true" : "false"; }
static bool wLocking(const char* t) { return setLockingEnabled(cfgTruthy(t)) == ConfigStatus::OK; }
static void rUds(String& o) { o += getUdsEnabled() ? "true" : "false"; }
static bool wUds(const char* t) { return setUdsEnabled(cfgTruthy(t)) == ConfigStatus::OK; }
static void rTpms(String& o) { o += getUdsTpmsEnabled() ? "true" : "false"; }
static bool wTpms(const char* t) { return setUdsTpmsEnabled(cfgTruthy(t)) == ConfigStatus::OK; }
static void rCanLog(String& o) { o += getCanLogEnabled() ? "true" : "false"; }
static bool wCanLog(const char* t) {
  bool on = cfgTruthy(t);
  if (setCanLogEnabled(on) != ConfigStatus::OK) return false;
  // Выключили — не оставляем открытую сессию: она дописывает хвост 5 минут и
  // закрывается сама через canLoggerAutoTick(false).
  if (!on) canLoggerAutoTick(false);
  return true;
}

// ------------------------------------------------------------------ table

static const CfgItem kTable[] = {
  // key, aliases, type, label, hint, min, max, options, group, radio, get, set
  {"remote_mode", "mode", CFG_ENUM, "Режим связи",
   "Сервер: данные и команды через интернет", 0, 0,
   "0=Только плата (без интернета);1=Через сервер", 0, true, rRemote, wRemote},
  {"server_base", "base", CFG_STR, "Адрес сервера", "https://...", 0, 0, "", 0, true,
   rBase, wBase},
  // The plain-HTTP home path (serverApiLanBase) is an internal fallback for a
  // server on the same network; it is not a user setting and was only confusing
  // people, so it is no longer published or editable.
  {"host_name", "hostname", CFG_STR, "Имя платы в сети", "латиница, цифры, дефис",
   0, 0, "", 0, true, rHost, wHost},
  {"ui_lite", "lite", CFG_BOOL, "Лёгкая главная страница",
   "быстрая страница без полного приложения", 0, 0, "", 0, false, rLite, wLite},

  {"wifi_ssid", "ssid", CFG_STR, "Wi-Fi сеть 1", "приоритет 1", 0, 0, "", 0, true,
   rSsid0, wSsid0},
  {"wifi_password", "password", CFG_PASS, "Пароль сети 1", "пусто — не менять", 0, 0,
   "", 0, false, rPass0, wPass0},
  {"wifi_ssid2", "ssid2", CFG_STR, "Wi-Fi сеть 2", "", 0, 0, "", 0, true, rSsid1, wSsid1},
  {"wifi_password2", "password2", CFG_PASS, "Пароль сети 2", "пусто — не менять", 0, 0,
   "", 0, false, rPass1, wPass1},
  {"wifi_ssid3", "ssid3", CFG_STR, "Wi-Fi сеть 3", "", 0, 0, "", 0, true, rSsid2, wSsid2},
  {"wifi_password3", "password3", CFG_PASS, "Пароль сети 3", "пусто — не менять", 0, 0,
   "", 0, false, rPass2, wPass2},
  {"ap_ssid", "", CFG_STR, "Точка доступа платы", "пусто — выключена", 0, 0, "", 0, true,
   rApSsid, wApSsid},
  {"ap_password", "", CFG_PASS, "Пароль точки доступа",
   "не короче 8 символов, пусто — не менять", 0, 0, "", 0, true, rApPass, wApPass},

  {"sleep_enable", "sleep", CFG_BOOL, "Глубокий сон", "усыплять плату при простое",
   0, 0, "", 1, false, rSleep, wSleep},
  {"sleep_after_h", "sleep_after", CFG_INT, "Сон после бездействия, ч", "", 1, 168, "", 1,
   false, rSleepAfter, wSleepAfter},
  {"wake_fast_min", "wake_fast", CFG_INT, "Пробуждение каждые, мин",
   "пока простой короче 7 суток", 1, 1440, "", 1, false, rWakeFast, wWakeFast},
  {"wake_slow_min", "wake_slow", CFG_INT, "Пробуждение после 7 суток, мин", "", 1, 1440,
   "", 1, false, rWakeSlow, wWakeSlow},
  {"tz_offset", "tz", CFG_INT, "Часовой пояс, смещение от UTC, ч", "для меток поездок",
   -14, 14, "", 1, false, rTz, wTz},

  {"vehicle_profile", "profile", CFG_ENUM, "Профиль машины", "авто по шине", 0, 0,
   "0=Авто;1=ZE1 (2018+);2=AZE0/ZE0 (2011-2017)", 2, false, rProfile, wProfile},
  {"charge_limit_pct", "charge_limit", CFG_INT, "Лимит заряда, %", "0 = выключено", 0, 95,
   "", 2, false, rCharge, wCharge},
  {"climate_minutes", "clim_min", CFG_ENUM, "Климат по звонку, мин",
   "сессия всегда ограничена", 0, 0, "5=5;10=10;15=15;20=20;30=30", 2, false, rClimate,
   wClimate},
  {"cell_report", "", CFG_ENUM, "Ячейки батареи в поездке", "", 0, 0,
   "0=Только дельта (max-min, мВ);1=Мин/макс + номер слабой", 2, false, rCell, wCell},
  {"tariff_day", "", CFG_DOUBLE, "Тариф день, руб/кВтч", "", 0, 0, "", 2, false,
   rTariffDay, wTariffDay},
  {"tariff_night", "", CFG_DOUBLE, "Тариф ночь, руб/кВтч", "", 0, 0, "", 2, false,
   rTariffNight, wTariffNight},
  {"night_from", "", CFG_INT, "Ночь с, час", "", 0, 23, "", 2, false, rNightFrom,
   wNightFrom},
  {"night_to", "", CFG_INT, "Ночь до, час", "", 0, 23, "", 2, false, rNightTo, wNightTo},

  {"modem_enable", "modem", CFG_BOOL, "Сотовый модем", "резерв. интернет и звонки", 0, 0,
   "", 3, false, rModem, wModem},
  {"modem_type", "", CFG_ENUM, "Тип модема", "", 0, 0, "0=SIM800;1=A7670", 3, false,
   rModemType, wModemType},
  {"modem_pwrkey", "", CFG_INT, "GPIO PWRKEY модема", "0 — не управляется", 0, 48, "", 3,
   false, rPwrkey, wPwrkey},
  {"modem800_apn", "apn", CFG_STR, "APN (SIM800)", "", 0, 0, "", 3, false, r800Apn,
   w800Apn},
  {"modem800_user", "apn_user", CFG_STR, "Логин APN (SIM800)", "обычно не нужен", 0, 0,
   "", 3, false, r800User, w800User},
  {"modem800_pass", "apn_pass", CFG_PASS, "Пароль APN (SIM800)", "пусто — не менять", 0, 0,
   "", 3, false, r800Pass, w800Pass},
  {"modem7670_apn", "", CFG_STR, "APN (A7670)", "", 0, 0, "", 3, false, r7670Apn,
   w7670Apn},
  {"modem7670_user", "", CFG_STR, "Логин APN (A7670)", "", 0, 0, "", 3, false, r7670User,
   w7670User},
  {"modem7670_pass", "", CFG_PASS, "Пароль APN (A7670)", "пусто — не менять", 0, 0, "", 3,
   false, r7670Pass, w7670Pass},
  {"modem7670_gps", "", CFG_BOOL, "GPS на A7670", "", 0, 0, "", 3, false, r7670Gps,
   w7670Gps},
  {"sim_limit_mb", "", CFG_INT, "Лимит трафика SIM, МБ/мес", "0 — без лимита", 0, 10240,
   "", 3, false, rSimLimit, wSimLimit},
  {"modem_call_enabled", "call_enable", CFG_BOOL, "Климат по звонку",
   "дозвон с разрешённого номера", 0, 0, "", 3, false, rCallEn, wCallEn},
  {"modem_call_num1", "call_num1", CFG_STR, "Разрешённый номер 1", "", 0, 0, "", 3, false,
   rCall1, wCall1},
  {"modem_call_num2", "call_num2", CFG_STR, "Разрешённый номер 2", "", 0, 0, "", 3, false,
   rCall2, wCall2},
  {"modem_call_num3", "call_num3", CFG_STR, "Разрешённый номер 3", "", 0, 0, "", 3, false,
   rCall3, wCall3},
  {"modem_call_num4", "call_num4", CFG_STR, "Разрешённый номер 4", "", 0, 0, "", 3, false,
   rCall4, wCall4},
  {"modem_call_num5", "call_num5", CFG_STR, "Разрешённый номер 5", "", 0, 0, "", 3, false,
   rCall5, wCall5},

  {"locking_enabled", "locking", CFG_BOOL, "Удалённая блокировка дверей",
   "не включайте, если в салоне дети", 0, 0, "", 4, false, rLocking, wLocking},
  {"uds_enable", "uds", CFG_BOOL, "Расширенная диагностика UDS", "опрос VCM/BCM/ABS/TMI",
   0, 0, "", 4, false, rUds, wUds},
  {"uds_tpms", "", CFG_BOOL, "TPMS по UDS", "только с датчиками давления", 0, 0, "", 4,
   false, rTpms, wTpms},
  // По умолчанию выключено: каждая сессия — до 7 МБ flash и трафика SIM, а
  // история поездок делит с ней тот же раздел.
  {"can_log", "canlog", CFG_BOOL, "Запись CAN-логов",
   "для разбора поездок, занимает место и трафик", 0, 0, "", 4, false, rCanLog, wCanLog},
};

static const char* const kGroups[] = {
    "Связь и доступ",
    "Питание и сон",
    "Машина и зарядка",
    "Модем и SIM",
    "Диагностика и безопасность"};

const CfgItem* cfgTable(uint8_t* count) {
  if (count) *count = (uint8_t)(sizeof(kTable) / sizeof(kTable[0]));
  return kTable;
}

int cfgCount() { return (int)(sizeof(kTable) / sizeof(kTable[0])); }

const char* cfgGroupName(uint8_t group) {
  const size_t n = sizeof(kGroups) / sizeof(kGroups[0]);
  return group < n ? kGroups[group] : "Прочее";
}

// "groups":["Связь и доступ", ...]  - the UI indexes these with item.group, so
// titles are defined once here instead of being duplicated in the page.
void cfgGroupsJson(String& out) {
  out += "\"groups\":[";
  const size_t n = sizeof(kGroups) / sizeof(kGroups[0]);
  for (size_t i = 0; i < n; i++) {
    if (i) out += ',';
    cfgJson(out, kGroups[i]);
  }
  out += ']';
}

static bool cfgKeyMatches(const CfgItem& it, const char* key) {
  if (!key || !*key) return false;
  if (!strcmp(it.key, key)) return true;
  if (!it.aliases || !*it.aliases) return false;
  const char* p = it.aliases;  // "a|b|c", compared without copying
  while (*p) {
    const char* sep = strchr(p, '|');
    size_t len = sep ? (size_t)(sep - p) : strlen(p);
    size_t kl = strlen(key);
    if (len == kl && !strncmp(p, key, len)) return true;
    if (!sep) break;
    p += len + 1;
  }
  return false;
}

int cfgIndexOf(const char* key) {
  const int n = cfgCount();
  for (int i = 0; i < n; i++) {
    if (cfgKeyMatches(kTable[i], key)) return i;
  }
  return -1;
}

void cfgValueJson(int index, String& out) {
  if (index < 0 || index >= cfgCount() || !kTable[index].read) return;
  kTable[index].read(out);
}

// ------------------------------------------------------------------ payload
//
// The board sends its own description so the admin form can be built from it.
// Nothing about a setting's meaning is repeated on the server: this is the only
// place that knows the labels, ranges and options.
static const char* typeName(CfgType t) {
  switch (t) {
    case CFG_BOOL: return "bool";
    case CFG_INT: return "int";
    case CFG_ENUM: return "enum";
    case CFG_STR: return "text";
    case CFG_PASS: return "password";
    case CFG_DOUBLE: return "number";
  }
  return "text";
}

// {"schema":[{key,type,label,hint,min,max,options,group,secret}, ...]}
void cfgSchemaJson(String& out) {
  out += "\"schema\":[";
  const int n = cfgCount();
  for (int i = 0; i < n; i++) {
    const CfgItem& it = kTable[i];
    if (i) out += ',';
    out += "{\"key\":";
    cfgJson(out, it.key);
    out += ",\"type\":";
    cfgJson(out, typeName(it.type));
    out += ",\"label\":";
    cfgJson(out, it.label);
    out += ",\"hint\":";
    cfgJson(out, it.hint);
    // Bounds are only sent when the row really has them: the tariff rows are
    // free numbers (0..0 in the table), and a browser handed max="0" shows the
    // input invalid and clamps the spinner, so the tariff looked uneditable.
    if ((it.type == CFG_INT || it.type == CFG_DOUBLE) && it.max > it.min) {
      out += ",\"min\":";
      cfgNum(out, it.min);
      out += ",\"max\":";
      cfgNum(out, it.max);
      if (it.type == CFG_DOUBLE) out += ",\"step\":\"0.01\"";
    }
    if (it.type == CFG_ENUM && it.options && *it.options) {
      out += ",\"options\":";
      cfgJson(out, it.options);
    }
    out += ",\"group\":";
    cfgNum(out, it.group);
    out += ",\"secret\":";
    out += (it.type == CFG_PASS) ? "true" : "false";
    // Older clients (the Android screen, the first server UI) ask for the keys
    // this setting had before the table existed. Publishing them here lets the
    // server hand out the same flat view without hard-coding a second list.
    if (it.aliases && *it.aliases) {
      out += ",\"aliases\":";
      cfgJson(out, it.aliases);
    }
    out += '}';
  }
  out += ']';
}

// {"values":{"remote_mode":1,"host_name":"leaf",...}}
// Secrets appear as true/false (is one stored), never as the value.
void cfgValuesJson(String& out) {
  out += "\"values\":{";
  const int n = cfgCount();
  for (int i = 0; i < n; i++) {
    if (i) out += ',';
    cfgJson(out, kTable[i].key);
    out += ':';
    cfgValueJson(i, out);
  }
  out += '}';
}

bool cfgApply(int index, const char* text) {
  if (index < 0 || index >= cfgCount() || !kTable[index].write) return false;
  bool ok = kTable[index].write(text ? text : "");
  // A radio-affecting write already flagged itself; mark here too so a caller
  // that only knows the row (not its getter) still triggers a re-apply.
  if (ok && kTable[index].radio) cfgMarkRadio();
  return ok;
}
