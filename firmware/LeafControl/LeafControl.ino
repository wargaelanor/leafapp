#include <WiFi.h>
#include <WebServer.h>
#include <AsyncUDP.h>
#include <ESPmDNS.h>
#include <NetBIOS.h>
#include <Update.h>
#include <ArduinoOTA.h>
#include <esp_sleep.h>
#include <esp_system.h>
#include <sys/time.h>
#include "configuration.h"
#include "wifiNets.h"
#include "configRegistry.h"
#include "cliParser.h"
#include "canLeafZE1.h"
#include "evCanLeaf.h"
#include "udsLeaf.h"
#include "ui.h"
#include "webapp_html.h"
#include "serverApi.h"
#include "modemManager.h"
#include "canLogger.h"
#include "tripLog.h"
#include "vehicleProfile.h"
#include "modemProbe.h"
#include "simTraffic.h"
#include "boardConfig.h"
#include <Preferences.h>

#if defined(LEAF_BOARD_TCALL) && (LEAF_BOARD_TCALL)
#define LEAF_FIRMWARE_VERSION "FR-TCall.192"
#define LEAF_FIRMWARE_DESCRIPTION "T-Call: trusted door-lock state (sleep bus no longer fakes open)"
#else
#define LEAF_FIRMWARE_VERSION "FR-2can.259"
#define LEAF_FIRMWARE_DESCRIPTION "T-2CAN: trusted door-lock state, honest tri-state lock in telemetry"
#endif

// Доступ к версии из других модулей (serverApi.cpp).
const char* leafFwVersion = LEAF_FIRMWARE_VERSION;

// The Arduino core creates loopTask with 8 KB of stack (main.cpp, weak
// getArduinoLoopTaskStackSize). handleApiStatus alone puts a 3.8 KB JSON buffer
// on that stack and the web server plus TCP callbacks stack on top, so a long
// uptime ended in "Guru Meditation: Unhandled debug exception" on core 1 — a
// corrupted return address, i.e. a stack overflow. Overriding the weak
// accessor is the only place the core reads it, so this raises the loop task
// to 16 KB for every build (the -D flag does not reach the prebuilt core).
size_t getArduinoLoopTaskStackSize(void) { return 16384; }

WebServer server(80);

// Сторож основного цикла: если loop() перестал двигаться (зависание в SPI,
// ожидании сокета, драйвере), плата сама перезагружается и снова поднимает
// веб-страницу и связь с сервером. gLoopBeat растёт в loop() и в длинных
// операциях (загрузка CAN-лога, OTA), чтобы они не считались зависанием.
volatile uint32_t gLoopBeat = 0;

static void loopWatchdogTask(void* arg) {
  (void)arg;
  uint32_t last = 0;
  uint8_t same = 0;
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(5000));
    uint32_t now = gLoopBeat;
    if (now == last) {
      if (++same >= 36) {          // 180 секунд без прогресса
        Serial.println("### watchdog: loop stalled 180 s, restart ###");
        delay(50);
        ESP.restart();
      }
    } else {
      same = 0;
      last = now;
    }
  }
}

bool captivePortalActive = false;
// Channel the softAP was actually started on. ESP32 has one radio, so the AP
// must share the STA channel or the driver hops between them and group
// (multicast) traffic is lost first - that broke leaf.local over mDNS while
// unicast (server sync) kept working. 0 = AP not started yet.
static uint8_t apChannelInUse = 0;
unsigned long rebootPendingAt = 0;
static uint8_t rebootPendingReason = 0;
// Applies saved network settings while the board runs: the AP is re-created
// only when its name/password/channel actually changed, mDNS/NBNS are re-bound
// only when the board name changed, and the STA re-associates only when the
// profile it is on actually changed. A reboot used to be the only way,
// which cost 30+ s of unreachable board and made "leave the settings page"
// look like a crash.
void applyNetworkSettingsNow();
RTC_DATA_ATTR static uint8_t lastSoftwareRestart = 0;

// The reason must survive the reset it describes. RTC memory was not reliable
// for this on a software reset, so it is kept in NVS and consumed on next boot.
static void recordSoftwareRestart(uint8_t reason) {
  lastSoftwareRestart = reason;
  Preferences prefs;
  if (prefs.begin("leafboot", false)) {
    prefs.putUChar("why", reason);
    prefs.end();
  }
}

static void loadSoftwareRestart() {
  Preferences prefs;
  if (!prefs.begin("leafboot", false)) return;
  lastSoftwareRestart = prefs.getUChar("why", 0);
  prefs.putUChar("why", 0);
  prefs.end();
}
// Largest gap between loop() iterations: proves whether a stalled HTTP
// response comes from a blocked main loop or only from the network.
static uint32_t maxLoopGapMs = 0;
static uint32_t lastLoopTickMs = 0;
static uint32_t developerSession = 0;
static unsigned long developerSessionSeenMs = 0;
static const unsigned long DEVELOPER_SESSION_MS = 15UL * 60UL * 1000UL;
static uint8_t currentWifiProfile = 0;
static volatile int lastWifiDisconnectReason = 0;
// Последний измеренный уровень сигнала STA. Нужен, чтобы в логе отвала
// видеть RSSI в момент потери связи, а не только код причины.
static volatile int lastWifiRssiDbm = 0;
// Set once NTP was started after the first successful Wi-Fi connection.
static bool timeSyncStarted = false;
// Last time someone opened a page or sent a command. Used to stop a forgotten
// phone on the board's AP from blocking STA retries forever.
static unsigned long lastUserActivityMs = 0;
// How many times the radio was restarted without getting a link back.
static uint8_t wifiRadioRestarts = 0;
// mDNS/NBNS state. They are also useful on the board's own access point, where
// there is no STA link at all, so they are started once the radio is up.
static bool mdnsUp = false;
// Name the responder is currently bound to. Re-binding needs mdns_free() +
// mdns_init(), which the code below notes is fragile: a failed one left the
// board without a name until the next reboot. So a settings save must only
// re-bind when the name actually changed, not on every save.
static char mdnsNameLive[64] = {0};
// Address the responder was started with. A reconnect to the same network with
// the same address does not need a rebind; only a new interface/address does.
// mdns_free() does not reliably release its sockets, so every needless rebind
// was a chance to lose the name until the retry won.
static uint32_t mdnsStaIp = 0;
// Last mDNS start attempt (used for the retry backoff in manageWiFi).
static unsigned long mdnsRetryMs = 0;
// Milliseconds since the STA link went down (0 while connected). Reported as
// wifi_down_s so a "board alive but unreachable" state is visible at a glance.
static unsigned long wifiStaDownSinceMs = 0;

// Отвалы Wi-Fi считаем в NVS: раньше всё жило только в RAM и обнулялось при
// каждом ресете, поэтому «постоянные провалы» нельзя было ни подтвердить, ни
// измерить. Теперь число отвалов и код последней причины видны в /api/status
// и переживают перезагрузку.
static uint32_t wifiDropCount = 0;
static int wifiDropReason = 0;
static unsigned long wifiStatsSavedMs = 0;
// Момент последнего отвала в секундах аптайма и свободный heap в этот момент.
// Без них «отвалилось» не отличить от «плата перезагрузилась» и от «кончилась
// память»: оба выглядят для страницы одинаково.
static uint32_t wifiDropUpS = 0;
static uint32_t wifiDropHeap = 0;
// Минимум свободного heap с момента загрузки: показывает, насколько близко
// плата подходила к пределу (38 КБ на T-2CAN — это уже впритык).
static uint32_t heapMin = 0xFFFFFFFF;
// Сколько длился самый медленный ответ /api/status: именно он висит, когда
// страница «теряет» плату.
static uint32_t statusMaxMs = 0;
// A deliberate WiFi.disconnect() (profile switch, radio restart, watchdog) also
// produces ARDUINO_EVENT_WIFI_STA_DISCONNECTED with reason 8 (ASSOC_LEAVE).
// Counting those as "drops" turned the number into noise: 32 000 of them were
// our own re-associations, not real link losses.
static bool wifiSelfDisconnect = false;
static unsigned long wifiSelfDisconnectMs = 0;
// When the current association attempt was started. The driver rejects a second
// begin() with "sta is connecting, cannot set config", so retries must wait.
static unsigned long wifiBeginMs = 0;
// The attempt reported NO_AP_FOUND at least once. The driver emits 201 followed
// by 36, so the last reason alone does not tell us the network is absent.
static bool wifiSawNoAp = false;
// When the current association was established: a disconnect within the first
// seconds is a failed attempt, not a real link loss.
static unsigned long wifiConnectedSinceMs = 0;
static uint32_t wifiKicks = 0;          // deliberate re-associations this boot
static uint32_t wifiGatewayFails = 0;   // "connected" but the gateway is silent
static unsigned long wifiLastGatewayProbeMs = 0;

// Крэш-«хлебная крошка»: номер участка loop(), который выполнялся последним.
// RTC-память переживает панику, поэтому после перезагрузки видно, где плата
// упала, даже когда нет доступа к serial. Отдаётся как crash_phase.
RTC_DATA_ATTR static uint8_t crashPhase = 0;
static uint8_t crashPhaseAtBoot = 0;
static uint8_t prevResetReason = 0xFF;
static const char* crashPhaseName(uint8_t phase) {
  switch (phase) {
    case 1: return "web";
    case 2: return "settings";
    case 3: return "modem";
    case 4: return "ota";
    case 5: return "can-bus";
    case 6: return "can-rx";
    case 7: return "evcan";
    case 8: return "bms";
    case 9: return "vin";
    case 10: return "uds";
    case 11: return "triplog";
    case 12: return "canlog";
    case 13: return "sequence";
    case 14: return "hvac";
    case 15: return "wifi";
    case 16: return "server";
    case 17: return "commands";
    case 18: return "serial";
    case 19: return "publish";
    case 20: return "chargelimit";
    case 21: return "sleep";
    default: return "";
  }
}

// Мини-журнал зависаний цикла: где именно loop() простоял долго. Без него
// «нажал обновить — плата пропала» не отличить от перезагрузки, а по имени
// leaf.local виноват может быть и mDNS, и зависший веб-сервер.
struct StallEntry { uint16_t ms; uint8_t phase; };
static StallEntry stalls[8];
static uint8_t stallCount = 0;
static uint16_t stallMaxMs = 0;

static void recordStall(uint32_t gapMs, uint8_t phase) {
  if (gapMs > 65535UL) gapMs = 65535UL;
  stalls[stallCount % 8].ms = (uint16_t)gapMs;
  stalls[stallCount % 8].phase = phase;
  stallCount++;
  if (gapMs > stallMaxMs) stallMaxMs = (uint16_t)gapMs;
}

// Замер каждой фазы цикла: максимум миллисекунд, который фаза занимала за
// проход. Нужен, чтобы найти «кто держит loop()», а не гадать по общему
// времени прохода.
static uint8_t phaseCur = 0;
static uint32_t phaseStartMs = 0;
static uint16_t phaseMaxMs[24] = {0};

static void phaseMark(uint8_t p) {
  uint32_t now = millis();
  if (phaseCur && phaseCur < 24) {
    uint32_t d = now - phaseStartMs;
    if (d > 65535UL) d = 65535UL;
    if (d > phaseMaxMs[phaseCur]) phaseMaxMs[phaseCur] = (uint16_t)d;
  }
  phaseCur = p;
  phaseStartMs = now;
}

#define PHASE(n) do { crashPhase = (uint8_t)(n); phaseMark((uint8_t)(n)); } while (0)

static void loadWifiStats() {
  Preferences prefs;
  if (!prefs.begin("leafwifi", true)) return;
  wifiDropCount = prefs.getULong("drops", 0);
  // Код причины храним как unsigned short: 300 (сторож) в char не влезает.
  wifiDropReason = (int)prefs.getUShort("reason", 0);
  bool v2 = prefs.getBool("dropsv3", false);
  prefs.end();
  // Старый счётчик включал наши собственные переподключения (32 000+ «отвалов»
  // при живом канале). Один раз обнуляем его, чтобы число снова что-то значило.
  if (!v2) {
    wifiDropCount = 0;
    wifiDropReason = 0;
    Preferences w;
    if (w.begin("leafwifi", false)) {
      w.putULong("drops", 0);
      w.putUShort("reason", 0);
      w.putBool("dropsv3", true);
      w.end();
    }
  }
}

static void saveWifiStats() {
  Preferences prefs;
  if (!prefs.begin("leafwifi", false)) return;
  prefs.putULong("drops", wifiDropCount);
  prefs.putUShort("reason", (unsigned short)wifiDropReason);
  prefs.end();
}

// У ESP32 одно радио: точка доступа обязана жить на канале STA. Если каналы
// разные, драйвер прыгает между ними — клиенты AP и mDNS-мультикаст
// (leaf.local с телефона) страдают первыми.
//
// The SSID/password currently on the air, sized like the NVS fields that hold
// them (ConfigString<64>). Together with apChannelInUse these let startSoftAp()
// recognise an unchanged AP and leave it running instead of restarting it.
static char apSsidLive[65] = {0};
static char apPassLive[65] = {0};

static uint8_t staChannelOr1() {
  int ch = (WiFi.status() == WL_CONNECTED) ? WiFi.channel() : 0;
  if (ch < 1 || ch > 13) ch = 1;
  return (uint8_t)ch;
}

// The channel the AP should use. While the STA is associated this is the house
// channel, because one radio cannot serve two. While it is not, the AP simply
// stays where it already is: falling back to channel 1 unconditionally retuned
// a working AP on every save made during a brief outage, and that channel hop
// is exactly what drops the mDNS multicast frames carrying leaf.local.
static uint8_t desiredApChannel() {
  if (WiFi.status() == WL_CONNECTED) {
    int ch = WiFi.channel();
    if (ch >= 1 && ch <= 13) return (uint8_t)ch;
  }
  if (apChannelInUse >= 1 && apChannelInUse <= 13) return apChannelInUse;
  return 1;
}

// Remembers what is actually on the air so an unchanged AP is left alone.
// Re-issuing softAP() with the same arguments still restarts the beacon: every
// client is dropped and the single radio is re-tuned. Since applyNetworkSettingsNow()
// runs after every saved-network edit, that used to knock leaf.local out for
// phones on each tap of "save".
static void noteApLive(const char* ssid, const char* pass, uint8_t ch) {
  strncpy(apSsidLive, ssid, sizeof(apSsidLive) - 1);
  apSsidLive[sizeof(apSsidLive) - 1] = '\0';
  strncpy(apPassLive, pass ? pass : "", sizeof(apPassLive) - 1);
  apPassLive[sizeof(apPassLive) - 1] = '\0';
  apChannelInUse = ch;
}

static void startSoftAp(bool force = false) {
  const char* ssid = getApSSID();
  const char* pass = getApPassword();
  if (strlen(ssid) == 0) {
    // Recovery AP: the saved STA password may be wrong, so the settings page
    // must remain reachable. It is open only in this fallback case.
    ssid = "LeafControl-Setup";
    pass = "";
  }
  uint8_t ch = desiredApChannel();
  if (!force && (WiFi.getMode() & WIFI_AP) != 0 && apChannelInUse == ch &&
      !strcmp(apSsidLive, ssid) && !strcmp(apPassLive, pass)) {
    Serial.printf("softAP(%s) unchanged, left running on ch=%u\n", ssid,
                  (unsigned)ch);
    return;
  }
  WiFi.setTxPower(WIFI_POWER_11dBm);
  bool ok = (strlen(pass) >= 8) ? WiFi.softAP(ssid, pass, ch)
                                : WiFi.softAP(ssid, "", ch);
  if (ok) {
    noteApLive(ssid, pass, ch);
  } else {
    apChannelInUse = 0;
  }
  Serial.printf("softAP(%s)=%s ch=%u ip=%s\n", ssid, ok ? "OK" : "FAIL",
                (unsigned)ch, WiFi.softAPIP().toString().c_str());
}

// The AP is raised before the STA knows its channel, so it usually starts on
// channel 1 while the house network runs on another one. With two different
// channels the driver hops, and broadcast/multicast frames (mDNS answers for
// leaf.local, captive-portal probes) are the first thing lost: the board still
// synced over unicast while its name was dead. Re-raise the AP on the STA
// channel once the association is known. Clients of the configuration AP are
// only expected while the STA is down, so this cannot drop a live session.
static void reconcileApChannel() {
  if (WiFi.status() != WL_CONNECTED) return;
  if ((WiFi.getMode() & WIFI_AP) == 0) return;
  if (strlen(getApSSID()) == 0) return;
  // Moving the AP re-tunes the single radio (softAP() with a new channel), and
  // that can drop the STA. With a phone on the AP the move is worse than a
  // mismatched channel, so leave both alone until that client is gone.
  if (WiFi.softAPgetStationNum() > 0) return;
  uint8_t want = (uint8_t)WiFi.channel();
  if (want < 1 || want > 13) return;
  if (apChannelInUse == want) return;
  const char* pass = getApPassword();
  bool ok = (strlen(pass) >= 8) ? WiFi.softAP(getApSSID(), pass, want)
                                : WiFi.softAP(getApSSID(), "", want);
  Serial.printf("WiFi: AP moved to the STA channel %u (was %u) %s\n",
                (unsigned)want, (unsigned)apChannelInUse, ok ? "OK" : "FAILED");
  if (ok) noteApLive(getApSSID(), pass, want);
}

// The board answers DNS on port 53 itself instead of using Arduino's
// DNSServer; the reasons are in the comment on apDnsHandle below.
static AsyncUDP apDns;
static bool apDnsActive = false;
static unsigned long apDnsRetryMs = 0;
static void apDnsStart();
static void apDnsStop();

static void syncCaptiveDns() {
  const bool apUp = (WiFi.getMode() & WIFI_AP) != 0;
  if (apUp && !apDnsActive && (long)(millis() - apDnsRetryMs) >= 0) {
    apDnsStart();
  } else if (!apUp && apDnsActive) {
    apDnsStop();
  }

  // The HTTP captive-portal hints keep their old meaning: they only make sense
  // while the board has no house connection and the AP is the only way in.
  const bool staUp = (WiFi.status() == WL_CONNECTED);
  const bool want = apUp && !staUp;
  if (want && !captivePortalActive) {
    captivePortalActive = true;
    Serial.printf("Captive portal helpers active at %s\n",
                  WiFi.softAPIP().toString().c_str());
  } else if (!want && captivePortalActive) {
    captivePortalActive = false;
    Serial.println("Captive portal helpers stopped (board is on the house network)");
  }
}

// The host name comes from a free-text settings field, but mDNS needs a single
// valid DNS label: lowercase letters, digits and dashes. Anything else (space,
// dot, underscore, Cyrillic) makes mdns_hostname_set() fail, and then the board
// has no name at all. Sanitize instead of failing.
static void mdnsSafeHost(char* out, size_t len) {
  const char* in = getHostName();
  size_t o = 0;
  for (; *in && o + 2 < len; in++) {
    char c = *in;
    if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-') {
      out[o++] = c;
    } else if (o > 0 && out[o - 1] != '-') {
      out[o++] = '-';
    }
  }
  while (o > 0 && out[o - 1] == '-') o--;
  if (o == 0) { memcpy(out, "leaf", 4); o = 4; }
  out[o] = 0;
}

// --- the board's own DNS on port 53 ---------------------------------------

// True if the wire-format question name equals the board's host name, with or
// without the ".local" suffix. On the house network names that are not ours are
// refused (RCODE 5) so the client retries the router's DNS instead of being
// sent to an address that cannot serve it.
static bool apDnsMatches(const uint8_t* q, size_t len) {
  char want[64];
  mdnsSafeHost(want, sizeof(want));   // e.g. "leaf"

  char got[80];
  size_t o = 0;
  size_t i = 0;
  while (i < len) {
    const uint8_t l = q[i];
    if (l == 0) break;
    if ((l & 0xC0) != 0) return false;  // no compression in a question
    i++;
    if (i + l > len || l == 0 || l > 63) return false;
    for (uint8_t k = 0; k < l; k++) {
      char c = (char)q[i + k];
      if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
      if (o < sizeof(got) - 2) got[o++] = c;
    }
    i += l;
    if (o < sizeof(got) - 2) got[o++] = '.';
  }
  while (o > 0 && got[o - 1] == '.') o--;
  got[o] = '\0';

  const size_t wl = strlen(want);
  if (o == wl && !memcmp(got, want, wl)) return true;               // "leaf"
  if (o == wl + 6 && !memcmp(got, want, wl) &&
      !memcmp(got + wl, ".local", 6)) return true;                  // "leaf.local"
  return false;
}

// Name resolution on the board itself, on port 53.
//
// Arduino's DNSServer cannot do this job. It answers every client with one
// fixed address (WiFi.softAPIP()) whatever interface the query came in on, so
// it had to be switched off entirely while the board was on the house network,
// or every LAN client asking it would get leaf.local = 192.168.4.1. That left a
// phone joined directly to the board's access point with no way to resolve
// leaf.local while the house link was up: it could only use the IP. Android
// does not fall back to mDNS by itself (iOS does), so the name worked on an
// iPhone and failed on an Android phone.
//
// The reply address is always the one the client dialled, so an AP client is
// sent to the access point address and a house-network client to the LAN
// address; both are interfaces the web server actually listens on.
//
// Which names are answered mirrors the HTTP redirect rule below, because the
// two must agree or a browser gets a 404:
//  - STA down: the board is the only DNS server the AP client will ever get
//    from DHCP and there is no route to the internet anyway, so every name is
//    answered with the board and handleNotFound redirects the foreign Host
//    header to the UI. This is the classic captive-portal behaviour.
//  - STA up: only the board's own name is answered. Other names are refused
//    (RCODE 5) so the client falls back to the router's DNS instead of being
//    sent to the board, which would not serve them.
static void apDnsHandle(AsyncUDPPacket& packet) {
  const size_t len = packet.length();
  if (len < 17) return;
  uint8_t* b = packet.data();
  // plain query (QR=0, OPCode=0, not truncated) with exactly one question
  if ((b[2] & 0x80) || (b[2] & 0x78) || (b[3] & 0x80)) return;
  if (b[4] != 0 || b[5] != 1) return;

  size_t i = 12;
  while (i < len) {
    const uint8_t l = b[i];
    if (l == 0) { i++; break; }
    if ((l & 0xC0) != 0 || i + l >= len) return;  // no compression in a question
    i += (size_t)l + 1;
  }
  if (i + 4 > len) return;  // QTYPE/QCLASS truncated
  const uint16_t qtype = (uint16_t)((b[i] << 8) | b[i + 1]);
  const size_t qend = i + 4;

  // Which address the client must be sent to: the one it dialled.
  const IPAddress dst = packet.localIP();
  const bool onAp = dst == WiFi.softAPIP();
  const bool onLan = WiFi.status() == WL_CONNECTED && dst == WiFi.localIP();
  if (!onAp && !onLan) return;  // queried at some other address: not ours

  const bool ownName = apDnsMatches(b + 12, len - 12);
  // On the access point this board is the client's only DNS server (DHCP hands
  // out no other), so every name is answered with the board and the HTTP layer
  // does the redirect. On the house network only our own name is ours; the rest
  // is refused so the client retries the router's DNS instead.
  const bool serve = onAp || ownName;

  static uint8_t out[512];
  if (qend + 16 > sizeof(out)) return;
  memcpy(out, b, qend);
  // QR=1, AA=1 (byte2 bit2), RD copied from the question (byte2 bit0)
  out[2] = (uint8_t)(0x80 | 0x04 | (b[2] & 0x01));
  out[3] = serve ? 0x00 : 0x05;                     // NoError / REFUSED
  out[4] = b[4]; out[5] = b[5];
  out[6] = 0; out[7] = 0;                           // answers filled below
  out[8] = 0; out[9] = 0; out[10] = 0; out[11] = 0;
  size_t n = qend;
  if (serve && (qtype == 1 || qtype == 255)) {      // A / ANY
    out[7] = 1;
    out[n++] = 0xC0; out[n++] = 0x0C;                        // question name
    out[n++] = 0x00; out[n++] = 0x01;                        // type A
    out[n++] = 0x00; out[n++] = 0x01;                        // class IN
    out[n++] = 0; out[n++] = 0; out[n++] = 0; out[n++] = 30;  // TTL 30 s
    out[n++] = 0x00; out[n++] = 0x04;                        // rdlength
    out[n++] = dst[0]; out[n++] = dst[1]; out[n++] = dst[2]; out[n++] = dst[3];
  }
  // packet.write() sends the reply back out of the interface the query
  // arrived on, so AP and LAN clients each get a usable address.
  packet.write(out, n);
}

// Port 53 can be taken by the stack's own resolver hooks, so a start failure is
// retried instead of lost until the next reboot.
static bool apDnsListen() {
  if (apDns.listen(53)) {
    apDns.onPacket(apDnsHandle);
    return true;
  }
  return false;
}

static void apDnsStart() {
  if (apDnsListen()) {
    apDnsActive = true;
    apDnsRetryMs = 0;
    Serial.printf("Board DNS on :53 (AP %s", WiFi.softAPIP().toString().c_str());
    if (WiFi.status() == WL_CONNECTED)
      Serial.printf(", LAN %s", WiFi.localIP().toString().c_str());
    Serial.println(")");
  } else {
    // Retried from syncCaptiveDns() rather than lost until the next reboot.
    apDnsRetryMs = millis() + 10000UL;
    Serial.println("Board DNS: cannot bind :53, retrying in 10 s");
  }
}

static void apDnsStop() {
  apDns.close();
  apDnsActive = false;
}

// Serve leaf.local over whichever interface is up. ESPmDNS answers on the AP
// interface too, so connecting straight to the board's access point works
// without knowing its IP. Idempotent: safe to call from several places.
//
// mdns_init() fails with "already initialized" once the responder was started,
// and mdns_free() does not always release the sockets immediately. A failed
// (re)bind therefore used to leave the board without a name until the next
// reboot — the very reason leaf.local stopped working. Now every failure is
// recorded and retried from manageWiFi().
static void startMdnsServices() {
  if (mdnsUp) return;
  char host[64];
  mdnsSafeHost(host, sizeof(host));
  if (!MDNS.begin(host)) {
    // Force a clean state once: a half-initialised responder never recovers.
    MDNS.end();
    if (!MDNS.begin(host)) {
      mdnsRetryMs = millis();
      Serial.println("Error starting mDNS service! (will retry)");
      return;
    }
  }
  // Announce the same name as instance too: Windows and Avahi list the
  // instance, and the stale "esp32-xxxx" name is what users picked before.
  MDNS.setInstanceName(host);
  MDNS.addService("http", "tcp", 80);
  MDNS.addServiceTxt("http", "tcp", "path", "/");
  mdnsUp = true;
  mdnsStaIp = (uint32_t)WiFi.localIP();
  strncpy(mdnsNameLive, host, sizeof(mdnsNameLive) - 1);
  mdnsNameLive[sizeof(mdnsNameLive) - 1] = '\0';
  Serial.printf("mDNS service started: %s.local (%s)\n", host,
                WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString().c_str()
                                              : WiFi.softAPIP().toString().c_str());
  if (!NBNS.begin(host)) {
    Serial.println("Error starting NBNS service!");
  } else {
    Serial.println("NBNS service started.");
  }
}

static void stopMdnsServices() {
  if (!mdnsUp) return;
  MDNS.end();
  NBNS.end();
  mdnsUp = false;
  mdnsStaIp = 0;
  mdnsNameLive[0] = '\0';   // nothing is announced any more
}


// State variables
bool wifiEnabled = false;
bool carIsAwake = false;

// Values read from car
float currentSOC = -1.0;
float cabinTemp = -99.0;
bool isChargingNow = false;
ChargerState currentChargerState = ChargerState::IDLE;
bool isHvacOn = false;
int8_t lockState = -1;
bool headlightsState = false;
bool doorFL = false;
bool doorFR = false;
bool doorRL = false;
bool doorRR = false;
bool doorTrunk = false;

// Deferred-publish state for the throttled EV-CAN handlers: a frame captured
// inside a throttle window sets the pending flag and managePendingPublishes()
// sends the latest cached value once the window expires.
static bool packPubPending = false;
static unsigned long packPubLastMs = 0;
static bool gidsPubPending = false;
static unsigned long gidsPubLastMs = 0;
static bool ambientPubPending = false;
static unsigned long ambientPubLastMs = 0;
void managePendingPublishes();
float currentSetpoint = -1.0;
float currentFanSpeed = -1.0;
bool isHeatingEnabled = false;
bool isCoolingEnabled = false;
VentilationMode currentVentilationMode = VentilationMode::UNKNOWN;
EvBatteryData evData;
unsigned long hvacTimerEndsMs = 0;
bool hvacTimerStopPending = false;
// Absolute (epoch) deadline of a bounded remote-climate session. millis()
// restarts after a reboot or a deep-sleep wake, so without an epoch deadline the
// armed session would silently lose its auto-off there and run forever.
uint32_t hvacDeadlineEpoch = 0;
// millis() of the sustained READY edge from 0x60D (both buses feed it through
// handleEvVehicleOn). 0 = the car is not READY. Used to release a remote
// climate session once the driver actually took over.
unsigned long hvacReadyOnSinceMs = 0;

bool validHvacMinutes(uint16_t minutes) {
  return minutes == 0 || minutes == 5 || minutes == 10 || minutes == 15 ||
         minutes == 20 || minutes == 30;
}

// Remote climate must always be bounded: the OEM TCU heartbeat (0x56E) and the
// BCM's latched "climate on" state both keep the blower running indefinitely if
// the board never arms a deadline. A start request without a duration therefore
// falls back to the last duration the user chose (settings page / app), and only
// if that is unset too, to 15 minutes. minutes == 0 never means "forever".
static const uint16_t kHvacDefaultMinutes = 15;

uint16_t hvacMinutesOrDefault(uint16_t minutes) {
  if (validHvacMinutes(minutes) && minutes > 0) return minutes;
  uint16_t last = (uint16_t)getClimateMinutes();

  if (validHvacMinutes(last) && last > 0) return last;
  return kHvacDefaultMinutes;
}

uint16_t hvacTimerRemainingMinutes() {
  if (hvacTimerEndsMs == 0) return 0;
  long remaining = (long)(hvacTimerEndsMs - millis());
  return remaining > 0 ? (uint16_t)((remaining + 59999L) / 60000L) : 0;
}

// True when a bounded remote-climate session is running (either clock form).
// hvacOnFrameTick() re-arms the deadline after an internal retry only when the
// session is unbounded, so a live countdown is never shortened by the retry.
bool hvacSessionBounded() {
  return hvacTimerEndsMs != 0 || hvacDeadlineEpoch != 0;
}

void cancelHvacTimer() {
  hvacTimerEndsMs = 0;
  hvacTimerStopPending = false;
  hvacDeadlineEpoch = 0;
}

void armHvacTimer(uint16_t minutes) {
  cancelHvacTimer();
  uint16_t bounded = hvacMinutesOrDefault(minutes);
  hvacTimerEndsMs = millis() + (unsigned long)bounded * 60000UL;
  // The epoch deadline is the one that survives a reboot or a deep-sleep wake:
  // millis() restarts there, so a millisecond-only deadline silently turns the
  // bounded session into an unlimited one.
  hvacDeadlineEpoch = boardEpoch() + (uint32_t)bounded * 60U;
}

// Called from the loop: keeps the millisecond deadline in sync with the epoch
// deadline and reports whether the bounded session has run out.
bool hvacDeadlineElapsed() {
  if (hvacDeadlineEpoch == 0) return hvacTimerEndsMs != 0 &&
                                  (long)(millis() - hvacTimerEndsMs) >= 0;
  uint32_t now = (uint32_t)boardEpoch();
  if (now < 1600000000UL) {
    // No usable clock. After a reboot the millisecond deadline was lost with
    // millis(), so prefer releasing the session: bounded is the safe side.
    return hvacTimerEndsMs == 0 || (long)(millis() - hvacTimerEndsMs) >= 0;
  }
  if ((long)(hvacDeadlineEpoch - now) <= 0) return true;
  // Keep both clocks aligned while the epoch is live: NTP or a phone update can
  // shift the wall clock, and a restored session must rebuild its local timer.
  hvacTimerEndsMs = millis() + (unsigned long)(hvacDeadlineEpoch - now) * 1000UL;
  return false;
}

// Deep sleep state (RTC memory survives deep sleep)
struct RtcState {
  uint32_t magic;
  uint64_t idleSec;           // seconds since last car activity
  float cachedSOC;
  float cachedCabin;
  float cachedSetpoint;
  float cachedFan;
  float cachedPackV;
  float cachedPackI;
  float cachedAmbient;
  int16_t cachedGids;
  int8_t cachedSOH;
  int8_t cachedLock;
  int8_t cachedVehicleOn;
  uint32_t cachedOdometerKm;
  char cachedVin[18];
  uint8_t cachedCharger;
  uint8_t cachedFlags;        // bit0 charging, bit1 hvac, bit2 heat, bit3 cool, bit4 packValid
  uint8_t cachedVent;
  uint8_t cachedDoors;        // bit0 FL, bit1 FR, bit2 RL, bit3 RR, bit4 trunk, bit5 headlights
  uint32_t climDeadlineEpoch; // bounded remote climate; survives reboot/deep sleep
};
RTC_DATA_ATTR RtcState rtcState = {0};
bool wokeFromTimer = false;
bool timerRefreshActive = false;

// Машина проснулась/едет/климат/зарядка — счётчик простоя сбрасывается.
// Раньше idleSec обнулялся только действиями пользователя в веб/приложении,
// поэтому через сутки плата начинала засыпать каждые 5-15 минут даже во время
// поездки: терялись поездки и пропадала веб-страница.
void noteVehicleAwake() {
  rtcState.idleSec = 0;
}

void noteCarActivity() {
  // A scheduled refresh wakes the CAN buses itself. Do not treat those frames
  // as user/car activity or the periodic wake would cancel the sleep schedule.
  if (timerRefreshActive) return;
  rtcState.idleSec = 0;
}

// --- Auto charge stop at a SOC threshold ------------------------------------
// Runs on the board so the limit works without the phone: while the charge
// is active and a valid SOC arrives, arm the 0x1DB MITM stop once.
static bool chargeLimitFired = false;
static bool chargeWasActive = false;
static uint8_t chargeLimitRetries = 0;
static unsigned long chargeLimitRetryAtMs = 0;

static void manageChargeLimit() {
  int limit = getChargeLimitPct();
  if (limit <= 0) return;
  // Combined detection, same as the status JSON: isChargingNow comes from
  // the CAR-CAN charger frame, which sleeps through most of a charge - the
  // EV-current session in tripLog is the one that actually sees it.
  bool chargingNow = isChargingNow || tripLogIsCharging();
  // New session: re-arm the check when the charge (re)starts.
  if (chargingNow && !chargeWasActive) {
    chargeLimitFired = false;
    chargeLimitRetries = 0;
    chargeLimitRetryAtMs = 0;
  }
  chargeWasActive = chargingNow;
  if (!chargingNow) return;

  // Retry logic: if the limit already fired but the charge is still going,
  // re-arm the MITM every 5 s (up to 3 retries). The first burst might not
  // have been enough for the VCM to act on.
  if (chargeLimitFired) {
    if (chargeLimitRetries < 3 && !evCanMitmActive() &&
        chargeLimitRetryAtMs != 0 && millis() - chargeLimitRetryAtMs > 5000) {
      chargeLimitRetries++;
      Serial.printf("### Charge limit retry %d/3 - re-arming MITM ###\n",
                    chargeLimitRetries);
      evCanArmChargeStop();
      chargeLimitRetryAtMs = millis();
    }
    return;
  }

  // Лимит задаётся по приборке: водитель видит именно её процент, а BMS
  // показывает меньше (на этой машине разница до ~9 п.п.). Поэтому берём
  // значение приборки (EV-CAN 0x59E), а BMS — только как запасной вариант.
  float dashSoc = evData.instrumentSOC;
  float bmsSoc = currentSOC;
  float soc = dashSoc;
  if (soc < 0.0f) soc = bmsSoc;
  if (soc < 0.0f) return;
  if (soc >= (float)limit) {
    chargeLimitFired = true;
    chargeLimitRetryAtMs = millis();
    Serial.printf("### Charge limit %d%% reached (dashboard %.1f, BMS %.1f) - stopping charge ###\n",
                  limit, dashSoc, bmsSoc);
    evCanArmChargeStop();
  }
}

void noteUserActivity() {
  timerRefreshActive = false;
  lastUserActivityMs = millis();
  noteCarActivity();
}

// Restore cached state after deep sleep wake
void restoreFromRtc() {
  if (rtcState.magic != 0xA71EE504) return;
  currentSOC = rtcState.cachedSOC;
  cabinTemp = rtcState.cachedCabin;
  currentSetpoint = rtcState.cachedSetpoint;
  currentFanSpeed = rtcState.cachedFan;
  lockState = rtcState.cachedLock;
  currentChargerState = (ChargerState)rtcState.cachedCharger;
  // RTC values are display-only until fresh CAN frames arrive after wake.
  // Reusing cached charger/pack validity here can create a fake charge or
  // make the trip logger account energy from a previous sleep period.
  isChargingNow = false;
  isHvacOn = rtcState.cachedFlags & 0x02;
  isHeatingEnabled = rtcState.cachedFlags & 0x04;
  isCoolingEnabled = rtcState.cachedFlags & 0x08;
  currentVentilationMode = (VentilationMode)rtcState.cachedVent;
  evData.soh = rtcState.cachedSOH;
  evData.gids = rtcState.cachedGids;
  evData.packVoltage = rtcState.cachedPackV;
  evData.packCurrent = rtcState.cachedPackI;
  evData.packDataValid = false;
  evData.packVoltageValid = false;
  evData.ambientTemp = rtcState.cachedAmbient;
  evData.vehicleOn = rtcState.cachedVehicleOn;
  if (evData.vehicleOn == 1) hvacReadyOnSinceMs = millis();
  evData.odometerKm = rtcState.cachedOdometerKm;
  memcpy(evData.vin, rtcState.cachedVin, sizeof(evData.vin));
  evData.vin[17] = '\0';
  doorFL = rtcState.cachedDoors & 0x01;
  doorFR = rtcState.cachedDoors & 0x02;
  doorRL = rtcState.cachedDoors & 0x04;
  doorRR = rtcState.cachedDoors & 0x08;
  doorTrunk = rtcState.cachedDoors & 0x10;
  headlightsState = rtcState.cachedDoors & 0x20;
  // A bounded remote-climate session must survive reboot/deep sleep: restore
  // its epoch deadline so the auto-off still fires (otherwise the heartbeat
  // restarted below would run without any limit).
  hvacDeadlineEpoch = rtcState.climDeadlineEpoch;

  }

// Save current state to RTC memory
void saveToRtc() {
  rtcState.magic = 0xA71EE504;
  rtcState.climDeadlineEpoch = hvacDeadlineEpoch;
  rtcState.cachedSOC = currentSOC;
  rtcState.cachedCabin = cabinTemp;
  rtcState.cachedSetpoint = currentSetpoint;
  rtcState.cachedFan = currentFanSpeed;
  rtcState.cachedPackV = evData.packVoltage;
  rtcState.cachedPackI = evData.packCurrent;
  rtcState.cachedAmbient = evData.ambientTemp;
  rtcState.cachedGids = evData.gids;
  rtcState.cachedSOH = evData.soh;
  rtcState.cachedLock = lockState;
  rtcState.cachedVehicleOn = evData.vehicleOn;
  rtcState.cachedOdometerKm = evData.odometerKm;
  strncpy(rtcState.cachedVin, evData.vin, sizeof(rtcState.cachedVin) - 1);
  rtcState.cachedVin[17] = '\0';
  rtcState.cachedCharger = (uint8_t)currentChargerState;
  rtcState.cachedFlags = (isChargingNow ? 0x01 : 0x00)
                       | (isHvacOn ? 0x02 : 0x00)
                       | (isHeatingEnabled ? 0x04 : 0x00)
                       | (isCoolingEnabled ? 0x08 : 0x00)
                       | (evData.packDataValid ? 0x10 : 0x00);
  rtcState.cachedVent = (uint8_t)currentVentilationMode;
  rtcState.cachedDoors = (doorFL ? 0x01 : 0x00)
                       | (doorFR ? 0x02 : 0x00)
                       | (doorRL ? 0x04 : 0x00)
                       | (doorRR ? 0x08 : 0x00)
                       | (doorTrunk ? 0x10 : 0x00)
                       | (headlightsState ? 0x20 : 0x00);
}

void resetData() {
    currentSOC = -1.0;
    cabinTemp = -99.0;
    isChargingNow = false;
    currentChargerState = ChargerState::IDLE;
    isHvacOn = false;
    lockState = -1;
    currentSetpoint = -1.0;
    currentFanSpeed = -1.0;
    isHeatingEnabled = false;
    isCoolingEnabled = false;
    currentVentilationMode = VentilationMode::UNKNOWN;
}

const char* chargerStateStr(ChargerState s) {
  switch (s) {
    case ChargerState::CHARGING: return "charging";
    case ChargerState::FINISHED: return "done";
    case ChargerState::INTERRUPTED: return "stopped";
    case ChargerState::WAITING: return "wait";
    default: return "";
  }
}

// Lightweight page for a poor link: a few kilobytes, no images, no scripts
// beyond the polling loop. Also the fallback entry point from the OTA page.
void handleLite() {
  noteUserActivity();
  NetworkClient& client = server.client();
  client.setTimeout(2000);
  String accept = server.header("Accept-Encoding");
  accept.toLowerCase();
#ifdef WEBAPP_GZ_ONLY
  bool useGzip = true;
#else
  bool useGzip = accept.indexOf("gzip") >= 0;
#endif
#ifdef WEBAPP_GZ_ONLY
  const unsigned char* body = LITE_HTML_GZ;
  const size_t len = LITE_HTML_GZ_LEN;
#else
  const unsigned char* body = useGzip ? LITE_HTML_GZ : (const unsigned char*)LITE_HTML;
  const size_t len = useGzip ? LITE_HTML_GZ_LEN : sizeof(LITE_HTML) - 1;
#endif
  server.setContentLength(len);
  server.sendHeader("Cache-Control", "no-store");
  if (useGzip) server.sendHeader("Content-Encoding", "gzip");
  server.send(200, "text/html; charset=utf-8", "");
  for (size_t off = 0; off < len; off += 1024) {
    if (!client.connected()) break;
    size_t chunk = len - off;
    if (chunk > 1024) chunk = 1024;
    if (client.write_P((const char*)body + off, chunk) != chunk) break;
  }
  client.stop();
}

// Root page: the light one by default. A fresh board must open instantly even
// over a poor link, and the full app is one tap away.
// Seconds since the Unix epoch. NTP is configured only after the board joins a
// router (STA), so AP-only boards have no wall clock. Keep the last known time
// in NVS, advance it with millis(), and accept the phone's clock via /api/time.
static Preferences clockPrefs;
static uint32_t clockBaseEpoch = 0;
static unsigned long clockBaseMs = 0;
static unsigned long clockSavedMs = 0;

static void clockPersist(uint32_t epoch) {
  clockBaseEpoch = epoch;
  clockBaseMs = millis();
  clockSavedMs = millis();
  if (!clockPrefs.begin("leafclock", false)) return;
  clockPrefs.putULong("e", epoch);
  clockPrefs.end();
}

void setBoardEpoch(uint32_t epoch) {
  if (epoch < 1600000000UL) return;
  struct timeval tv;
  tv.tv_sec = (time_t)epoch;
  tv.tv_usec = 0;
  settimeofday(&tv, nullptr);
  clockPersist(epoch);
  Serial.printf("[time] clock set to %lu\n", (unsigned long)epoch);
}

// Restore the stored epoch once, early in setup. Without this tripLog's
// time(nullptr) stays 0 and no trip/charge record is ever started.
void clockRestore() {
  if (clockBaseEpoch) return;
  if (!clockPrefs.begin("leafclock", false)) return;
  uint32_t stored = clockPrefs.getULong("e", 0);
  clockPrefs.end();
  if (stored < 1600000000UL) return;
  uint32_t restored = stored + millis() / 1000UL;
  setBoardEpoch(restored);
  Serial.println("[time] restored from NVS (approximate, awaiting NTP/phone)");
}

unsigned long boardEpoch() {
  time_t now = time(nullptr);
  if (now > 1600000000) {
    uint32_t real = (uint32_t)now;
    // Persist at most once per ten minutes; NVS wears out otherwise.
    if (millis() - clockSavedMs > 600000UL) clockPersist(real);
    return real;
  }
  if (!clockBaseEpoch) return 0;
  return clockBaseEpoch + (millis() - clockBaseMs) / 1000UL;
}

// The Android app knows the real time and pushes it when the board reports 0.
void handleApiTime() {
  uint32_t epoch = server.hasArg("epoch") ? (uint32_t)server.arg("epoch").toInt() : 0;
  if (epoch < 1600000000UL) {
    server.send(400, "application/json", "{\"ok\":false}");
    return;
  }
  setBoardEpoch(epoch);
  server.send(200, "application/json", "{\"ok\":true}");
}


// ---- Первый запуск: выбор режима ------------------------------------------
// Флаг хранится в NVS. Пока он не выставлен, корневая страница показывает
// экран выбора между локальной работой и сервером.
static Preferences setupPrefs;

static bool setupDone() {
  if (!setupPrefs.begin("leafsetup", true)) return false;  // нет записи — первый запуск
  bool done = setupPrefs.getBool("done", false);
  setupPrefs.end();
  return done;
}

static void setSetupDone(bool value) {
  if (setupPrefs.begin("leafsetup", false)) {
    setupPrefs.putBool("done", value);
    setupPrefs.end();
  }
}

void handleSetup() {
  server.sendHeader("Cache-Control", "no-store");
  server.send_P(200, "text/html; charset=utf-8", SETUP_HTML);
}

void handleSetupChoose() {
  int mode = server.arg("mode").toInt();
  RemoteTransport transport = (mode == 1) ? RemoteTransport::SERVER : RemoteTransport::LOCAL;
  setRemoteTransport(transport);
  setSetupDone(true);
  server.sendHeader("Location", "/", true);
  server.send(303, "text/plain", "");
}

void handleSetupInfo() {
  String out = "{\"login\":\"";
  out += serverApiLogin();
  out += "\",\"password\":\"";
  out += serverApiPassword();
  out += "\",\"claim_code\":\"";
  out += serverApiClaimCode();
  out += "\",\"server\":\"";
  out += serverApiBase();
  out += "\",\"apk\":\"";
  out += serverApiBase();
  out += "/app.apk\"}";
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", out);
}

void handleRootEntry() {
  if (!setupDone()) { handleSetup(); return; }
#if LEAF_PROFILE_NET
  // Net build: there is exactly one page, no lite/full switch.
  handleRoot();
#else
  // Вид страницы выбирает пользователь и он запоминается в NVS; режим связи
  // на это больше не влияет.
  if (getUiLite()) handleLite();
  else handleRoot();
#endif
}

// Defined near the OTA handlers; the net page posts /fw_update to it.
void handleServerFirmwareUpdate();

// /ui?mode=lite|full — remembers the choice in NVS so it survives a reboot.
void handleUiSwitch() {
  bool lite = server.arg("mode") != "full";
  setUiLite(lite);
  server.sendHeader("Location", "/", true);
  server.send(303, "text/plain", "");
}

void handleRoot() {
  noteUserActivity();
  // A disconnected client must not hold the single-threaded WebServer for
  // 5 seconds per chunk. Abort this response on the first short write.
  // The page is sent gzipped when the browser accepts it: over the board's own
  // access point the uncompressed 100 KB took minutes, the gzip copy is ~25 KB.
  NetworkClient& client = server.client();
  client.setTimeout(2000);
#ifdef WEBAPP_GZ_ONLY
  // T-Call: сырой HTML не зашит (место под второй OTA-слот), всегда gzip.
  bool useGzip = true;
#else
  String accept = server.header("Accept-Encoding");
  accept.toLowerCase();
  bool useGzip = accept.indexOf("gzip") >= 0;
#endif
  const unsigned char* body = useGzip ? INDEX_HTML_GZ : (const unsigned char*)INDEX_HTML;
  const size_t htmlLen = useGzip ? INDEX_HTML_GZ_LEN : sizeof(INDEX_HTML) - 1;
  server.setContentLength(htmlLen);
  server.sendHeader("Vary", "Accept-Encoding");
  server.sendHeader("Cache-Control", "no-store, no-cache, must-revalidate");
  if (useGzip) server.sendHeader("Content-Encoding", "gzip");
  server.send(200, "text/html; charset=utf-8", "");
  size_t chunkIndex = 0;
  for (size_t offset = 0; offset < htmlLen; offset += 2048) {
    if (!client.connected()) break;
    size_t chunk = htmlLen - offset;
    if (chunk > 2048) chunk = 2048;
    if (client.write_P((const char*)body + offset, chunk) != chunk) break;
    if ((++chunkIndex & 3) == 0) delay(0);   // yield every 8 KB
  }
  client.stop();
}

// Vehicle picture and the status overlays for the PWA. They live in PROGMEM and
// are streamed in chunks, so the UI served by the board itself is complete
// without any external files.
static void streamProgmemImage(const unsigned char* data, size_t len, const char* type) {
  NetworkClient& client = server.client();
  client.setTimeout(750);
  server.setContentLength(len);
  server.sendHeader("Cache-Control", "no-store, no-cache, must-revalidate");
  server.send(200, type, "");
  size_t offset = 0;
  while (offset < len && client.connected()) {
    size_t chunk = len - offset;
    if (chunk > 1024) chunk = 1024;
    if (client.write_P((const char*)data + offset, chunk) != chunk) break;
    offset += chunk;
    delay(0);
  }
  client.stop();
}

void handleLeafImg() {
  streamProgmemImage(LEAF_IMG, LEAF_IMG_LEN, LEAF_IMG_TYPE);
}

// The PWA asks for car-lights.png / car-cable.png / car-wheel1..4.png; serve
// whichever are embedded, 404 for the rest (the page hides a missing layer).
void handleWebAppImage() {
  String path = server.uri();
  for (size_t i = 0; i < WEBAPP_ASSET_COUNT; i++) {
    if (path == WEBAPP_ASSETS[i].path) {
      streamProgmemImage(WEBAPP_ASSETS[i].data, WEBAPP_ASSETS[i].len, WEBAPP_ASSETS[i].type);
      return;
    }
  }
  server.send(404, "text/plain", "not found");
}

// Start a listen-only MCP2515 clock/bitrate sweep (Port A never transmits).
void handleApiEvScan() {
  noteUserActivity();
  if (!evCanIsUp()) {
    server.send(503, "application/json", "{\"error\":\"evcan_not_ready\"}");
    return;
  }
  evCanRequestScan();
  server.send(202, "application/json", "{\"scan\":\"started\"}");
}

// Scan 2.4 GHz networks from the settings page. The phone keyboard is the
// usual source of a wrong SSID/password, so show what the board actually sees.
void handleWifiScan() {
  noteUserActivity();
  int n = WiFi.scanNetworks(false, true);
  String json = "[";
  int added = 0;
  for (int i = 0; i < n && added < 20; i++) {
    String ssid = WiFi.SSID(i);
    if (ssid.length() == 0) continue;
    if (added) json += ",";
    json += "{\"ssid\":\"";
    for (size_t k = 0; k < ssid.length(); k++) {
      char c = ssid[k];
      if (c == '"' || c == '\\') json += '\\';
      if (c >= 32) json += c;
    }
    json += "\",\"rssi\":";
    json += String(WiFi.RSSI(i));
    json += ",\"enc\":";
    json += String(WiFi.encryptionType(i) == WIFI_AUTH_OPEN ? 0 : 1);
    json += "}";
    added++;
  }
  json += "]";
  WiFi.scanDelete();
  server.send(200, "application/json", json);
}

// Render the last raw payload of a Port B ID as hex ("-" when never seen).
static void hexFromBuf(const uint8_t* buf, uint8_t len, char* out, size_t outSize) {
  if (len == 0) { snprintf(out, outSize, "-"); return; }
  size_t used = 0;
  out[0] = '\0';
  for (uint8_t i = 0; i < len && used + 4 < outSize; i++) {
    used += snprintf(out + used, outSize - used, i ? " %02X" : "%02X", buf[i]);
  }
}

static void jsonHexPayload(uint32_t id, char* out, size_t outSize) {
  uint8_t buf[8];
  uint8_t len = dbgLastFrame(id, buf);
  hexFromBuf(buf, len, out, outSize);
}

// Gear shown in the UI. The UDS answer needs an extended session, while the
// 0x421 broadcast carries the same selector position all the time, so prefer
// the fresh UDS value and fall back to a fresh 0x421 frame. A stale value is
// worse than none: after the car sleeps, the last "P" is not a fact.
static const char* gearTextFresh() {
  if (udsData.gearMs && millis() - udsData.gearMs < 30000UL) {
    const char* t = udsGearText();
    if (t[0]) return t;
  }
  uint32_t age = selectorAgeMs();
  if (age != UINT32_MAX && age < 30000UL) {
    switch (evData.selectorGear) {
      case 1: return "P";
      case 2: return "R";
      case 3: return "N";
      case 4: return "D";
      case 7: return "Eco";
      default: break;
    }
  }
  return "";
}

void handleApiStatus() {
  const uint32_t statusT0 = millis();
  noteUserActivity();  bool sequenceActive = (activeSequence != CanSequence::NONE);
  float gLat = 0, gLon = 0, gAlt = 0, gSpd = 0;
  uint32_t gAge = 0;
  bool gpsValid = modemGpsFix(&gLat, &gLon, &gAlt, &gSpd, &gAge);
  SimTrafficInfo simInfo = simTrafficInfo();
  char json[4000];
  // Stall ring buffer as a compact array: phase name + milliseconds.
  char stallJson[260];
  stallJson[0] = '\0';
  {
    size_t off = 0;
    uint8_t n = stallCount < 8 ? stallCount : 8;
    for (uint8_t i = 0; i < n; i++) {
      const StallEntry& e = stalls[(stallCount - n + i) % 8];
      int w = snprintf(stallJson + off, sizeof(stallJson) - off, "%s{\"p\":%u,\"ms\":%u}",
                       off ? "," : "", (unsigned)e.phase, (unsigned)e.ms);
      if (w <= 0 || off + (size_t)w >= sizeof(stallJson) - 2) break;
      off += (size_t)w;
    }
    stallJson[off] = '\0';
  }
  // Worst time per loop phase: "who holds the loop", by phase number.
  char pmaxJson[180];
  pmaxJson[0] = '\0';
  {
    size_t off = 0;
    for (uint8_t p = 1; p <= 21; p++) {
      int w = snprintf(pmaxJson + off, sizeof(pmaxJson) - off, "%s%u",
                       off ? "," : "", (unsigned)phaseMaxMs[p]);
      if (w <= 0 || off + (size_t)w >= sizeof(pmaxJson) - 2) break;
      off += (size_t)w;
    }
    pmaxJson[off] = '\0';
  }
  char h1db[26], h5bc[26], h7bb[26], h79a[26], h5c0[26], h1dba[26];
  jsonHexPayload(0x1DB, h1db, sizeof(h1db));
  jsonHexPayload(0x5BC, h5bc, sizeof(h5bc));
  jsonHexPayload(0x7BB, h7bb, sizeof(h7bb));
  jsonHexPayload(0x79A, h79a, sizeof(h79a));
  uint8_t evTemp[8], evPack[8];
  hexFromBuf(evTemp, evCanRawTemp(evTemp), h5c0, sizeof(h5c0));
  hexFromBuf(evPack, evCanRawPack(evPack), h1dba, sizeof(h1dba));
  int jsonLength = snprintf(json, sizeof(json),
    "{\"fw\":\"%s\",\"fw_desc\":\"%s\",\"board\":\"%s\",\"soc\":%.1f,\"cabin\":%.1f,\"charging\":%d,\"charger\":\"%s\",\"hvac\":%d,"
    "\"lock\":%d,\"setpoint\":%.1f,\"fan\":%.0f,\"heat\":%d,\"cool\":%d,\"vent\":%d,"
    "\"soh\":%d,\"gids\":%d,\"v\":%.1f,\"i\":%.1f,\"power\":%.1f,\"pack\":%d,\"vvalid\":%d,\"amb\":%.1f,"
    "\"isoc\":%.1f,\"irange\":%d,\"btemp\":%.1f,\"cdelta\":%d,"
    "\"cmin\":%d,\"cmax\":%d,\"cavg\":%d,\"cweak\":%d,\"cage\":%lu,"
    "\"odo\":%lu,\"vin\":\"%s\",\"hvac_timer\":%u,"
    "\"on\":%d,\"seq\":%d,\"last_seq\":%d,\"last_seq_source\":\"%s\",\"last_seq_ms\":%lu,\"locking\":%d,\"lights\":%d,"
    "\"evcan\":%d,\"rxonly\":%d,\"fa\":%lu,\"fb\":%lu,"
    "\"evclk\":\"%s\",\"evkbps\":\"%s\",\"evscan\":%d,\"evlock\":%d,"
    "\"evchip\":%d,\"evcfg\":%d,\"evrec\":%u,\"evtec\":%u,\"eveflg\":%u,\"evbest\":%u,\"evrst\":%lu,"
    "\"twai\":%u,\"btec\":%u,\"brec\":%u,\"fage\":%lu,\"lmax\":%lu,"
    "\"bmsq\":%lu,\"bmsr\":%lu,\"vinq\":%lu,\"vinr\":%lu,"
    "\"r1db\":\"%s\",\"r5bc\":\"%s\",\"r7bb\":\"%s\",\"r79a\":\"%s\","
    "\"r5c0\":\"%s\",\"r1dba\":\"%s\","
    "\"bmslen\":%u,\"bmsgot\":%u,\"bmsgrp\":%u,\"bmsff\":%lu,"
    "\"bmsage\":%lu,\"bmsfail\":%lu,\"bmsreq\":%u,\"bmscd\":%lu,"
    "\"modem\":\"%s\",\"uptime\":%lu,\"epoch\":%lu,\"free_heap\":%lu,\"psram\":%u,\"psram_free\":%u,\"reset_reason\":%d,\"software_restart\":%u,"
    "\"remote_mode\":%d,\"ui_lite\":%d,"
    "\"wifi_status\":%d,\"wifi_rssi\":%d,\"wifi_profile\":%u,\"wifi_disconnect\":%d,"
    "\"wifi_down_s\":%lu,"
    "\"wifi_drops\":%lu,\"wifi_drop_reason\":%d,\"wifi_ch\":%d,"
    "\"wifi_kicks\":%lu,\"wifi_gw_fails\":%lu,\"crash_phase\":%u,\"crash_at\":\"%s\","
    "\"ap_ch\":%u,\"wifi_mode\":%d,"
    "\"ap_clients\":%u,"
    "\"trips\":%u,\"charges\":%u,\"driving\":%d,\"fs_free\":%lu,\"fs_total\":%lu,\"fs_repaired\":%d,\"hist_fail\":%lu,"
    "\"sim_day_mb\":%.2f,\"sim_week_mb\":%.2f,\"sim_month_mb\":%.2f,"
    "\"sim_total_mb\":%.2f,\"sim_limit_mb\":%d,\"sim_blocked\":%d,"
    "\"night_from\":%u,\"night_to\":%u,\"tariff_day\":%.2f,\"tariff_night\":%.2f,"
    "\"sleep_on\":%d,\"sleep_after_h\":%d,\"wake_fast_min\":%d,\"idle_s\":%lu,"
    "\"charge_limit\":%d,\"mitm_sent\":%lu,\"mitm_armed\":%u,"
    "\"chg_fired\":%d,\"chg_active\":%d,\"chg_ev\":%d,"
    "\"uds\":{\"gear\":\"%s\",\"v12\":%.2f,\"i12\":%.2f,\"plug\":%d,\"mode\":%d,"
      "\"spd\":%.1f,\"obc\":%d,\"qc\":%lu,\"l1l2\":%lu,\"motor\":%.0f,\"swa\":%.0f,"
      "\"brake\":%d,\"accel\":%d,\"eco\":%d,\"pedal\":%d,\"ac\":%d,\"rh\":%d,"
      "\"tpms\":[%.0f,%.0f,%.0f,%.0f],\"tpmsok\":%d,\"rq\":%lu,\"rs\":%lu},"
    "\"gps\":{\"lat\":%.5f,\"lon\":%.5f,\"age\":%lu},"
    "\"heap_min\":%lu,\"status_max_ms\":%lu,"
    "\"wifi_drop_up\":%lu,\"wifi_drop_heap\":%lu,\"prev_rst\":%u,\"srv_tls\":%d,"
    "\"lan_base\":\"%s\",\"mdns\":%d,\"stall_max\":%u,\"stalls\":[%s],"
    "\"pmax\":[%s],"
    "\"server_age\":%ld}",
    LEAF_FIRMWARE_VERSION, LEAF_FIRMWARE_DESCRIPTION, BOARD_NAME,
    currentSOC, cabinTemp, (isChargingNow || tripLogIsCharging()) ? 1 : 0, chargerStateStr(currentChargerState),
    isHvacOn ? 1 : 0, (int)lockState, currentSetpoint, currentFanSpeed,
    isHeatingEnabled ? 1 : 0, isCoolingEnabled ? 1 : 0, (int)currentVentilationMode,
    evData.soh, evData.gids, evData.packVoltage, evData.packCurrent, evData.packPower,
    evData.packDataValid ? 1 : 0, evData.packVoltageValid ? 1 : 0, evData.ambientTemp,
    evData.instrumentSOC, evData.instrumentRange, evData.batteryTemp, evData.cellDeltaMv,
    evData.cellMvMin, evData.cellMvMax, evData.cellMvAvg, evData.cellWeakNo,
    (unsigned long)(evData.cellReadMs ? (millis() - evData.cellReadMs) / 1000UL : 0UL),
    (unsigned long)evData.odometerKm, evData.vin, hvacTimerRemainingMinutes(),
    (int)evData.vehicleOn,
    sequenceActive ? 1 : 0, (int)lastSequenceType(), lastSequenceSource(), lastSequenceStartedMs(),
    getLockingEnabled() ? 1 : 0, headlightsState ? 1 : 0,
    evCanIsUp() ? 1 : 0, LEAF_CAN_RX_ONLY, (unsigned long)canFramesA, (unsigned long)canFramesB,
    evCanClockName(), evCanBitrateName(), evCanScanActive() ? 1 : 0, evCanIsLocked() ? 1 : 0,
    evCanChipCheckOk() ? 1 : 0, evCanConfigWritesOk() ? 1 : 0,
    (unsigned)evCanRxErrorCount(), (unsigned)evCanTxErrorCount(), (unsigned)evCanErrorFlags(),
    (unsigned)evCanScanBestFrames(),
    (unsigned long)evCanHardResetCount(),
    (unsigned)canBusState(), (unsigned)canBusTxErrors(), (unsigned)canBusRxErrors(),
    (unsigned long)evCanLastFrameAgeSec(),
    (unsigned long)maxLoopGapMs,
    (unsigned long)bmsQueryRequests(), (unsigned long)bmsQueryResponses(),
    (unsigned long)vinQueryRequests(), (unsigned long)vinQueryResponses(),
    h1db, h5bc, h7bb, h79a, h5c0, h1dba,
    (unsigned)bmsLastExpectedLength(), (unsigned)bmsLastReceivedLength(),
    (unsigned)bmsLastGroupId(), (unsigned long)bmsFirstFrames(),
    (unsigned long)bmsLastReplyAgeSec(), (unsigned long)bmsFailureCount(),
    (unsigned)bmsRequestedGroupId(), (unsigned long)bmsCooldownLeftSec(),
    modemGetStateStr(), (unsigned long)(millis() / 1000UL), (unsigned long)boardEpoch(),
    (unsigned long)ESP.getFreeHeap(), (unsigned)ESP.getPsramSize(), (unsigned)ESP.getFreePsram(),
    (int)esp_reset_reason(), (unsigned int)lastSoftwareRestart,
    (int)getRemoteTransport(), getUiLite() ? 1 : 0,
    (int)WiFi.status(), WiFi.status() == WL_CONNECTED ? WiFi.RSSI() : 0,
    (unsigned int)(currentWifiProfile + 1), lastWifiDisconnectReason,
    (unsigned long)(wifiStaDownSinceMs ? (millis() - wifiStaDownSinceMs) / 1000UL : 0UL),
    (unsigned long)wifiDropCount, wifiDropReason, (int)staChannelOr1(),
    (unsigned long)wifiKicks, (unsigned long)wifiGatewayFails,
    (unsigned)crashPhaseAtBoot, crashPhaseName(crashPhaseAtBoot),
    (unsigned)apChannelInUse, (int)WiFi.getMode(),
    (unsigned)WiFi.softAPgetStationNum(),
    (unsigned)tripLogTripsCount(), (unsigned)tripLogChargesCount(),
    (evData.vehicleOn == 1 || tripLogIsDriving() || fabsf(evData.packPower) > 1.0f) ? 1 : 0,
    (unsigned long)canLoggerFreeBytes(), (unsigned long)canLoggerTotalBytes(),
    canLoggerWasRepaired() ? 1 : 0,
    (unsigned long)tripLogHistWriteFails(),
    simInfo.dayMb, simInfo.weekMb, simInfo.monthMb, simInfo.totalMb,
    getSimTrafficLimitMb(), simInfo.blocked ? 1 : 0,
    (unsigned)tripLogNightFrom(), (unsigned)tripLogNightTo(),
    tripLogTariffDay(), tripLogTariffNight(),
    getSleepEnabled() ? 1 : 0, getSleepAfterHours(), getWakeFastMinutes(),
    (unsigned long)rtcState.idleSec,
    getChargeLimitPct(),
    (unsigned long)evCanMitmSentCount(), (unsigned)evCanMitmArmedCount(),
    chargeLimitFired ? 1 : 0,
    (isChargingNow || tripLogIsCharging()) ? 1 : 0,
    tripLogIsCharging() ? 1 : 0,
    gearTextFresh(), (double)udsData.v12, (double)udsData.i12,
    (int)udsData.plug, (int)udsData.chargeMode,
    (double)udsData.speed, udsData.obcW,
    (unsigned long)udsData.qcCount, (unsigned long)udsData.l1l2Count,
    (double)udsData.motorTempC, (double)udsData.swaDeg,
    udsData.brakeRaw, udsData.accelPos,
    (int)udsData.eco, (int)udsData.epedal, (int)udsData.acOn, (int)udsData.rearHeater,
    (double)udsData.tpmsKpa[0], (double)udsData.tpmsKpa[1],
    (double)udsData.tpmsKpa[2], (double)udsData.tpmsKpa[3],
    (int)udsData.tpmsSeen,
    (unsigned long)udsData.reqCount, (unsigned long)udsData.respCount,
    gpsValid ? gLat : 0.0, gpsValid ? gLon : 0.0,
    (unsigned long)(gpsValid ? gAge / 1000UL : 0UL),
    (unsigned long)heapMin, (unsigned long)statusMaxMs,
    (unsigned long)wifiDropUpS, (unsigned long)wifiDropHeap, (unsigned)prevResetReason,
    serverApiLastTls(), serverApiLanBase(),
    mdnsUp ? 1 : 0, (unsigned)stallMaxMs, stallJson, pmaxJson,
    (long)(serverApiLastOkMs() ? (millis() - serverApiLastOkMs()) / 1000UL : -1L));
  if (jsonLength < 0 || (size_t)jsonLength >= sizeof(json)) {
    // Never answer 500 here: the page treats a failed status as "board is
    // gone" and blanks every tile. A short but valid status keeps the UI
    // alive (it just shows fewer values) while the reason is logged.
    Serial.printf("[status] JSON overflow: required=%d capacity=%u\n",
                  jsonLength, (unsigned)sizeof(json));
    char fallback[512];
    int fl = snprintf(fallback, sizeof(fallback),
                      "{\"fw\":\"%s\",\"board\":\"%s\",\"soc\":%.1f,\"charging\":%d,"
                      "\"hvac\":%d,\"lock\":%d,\"on\":%d,\"heap_min\":%lu,"
                      "\"status_max_ms\":%lu,\"stall_max\":%u,\"mdns\":%d,"
                      "\"server_age\":%ld,\"truncated\":1}",
                      LEAF_FIRMWARE_VERSION, BOARD_NAME, currentSOC,
                      (isChargingNow || tripLogIsCharging()) ? 1 : 0,
                      isHvacOn ? 1 : 0, (int)lockState, (int)evData.vehicleOn,
                      (unsigned long)heapMin, (unsigned long)statusMaxMs,
                      (unsigned)stallMaxMs, mdnsUp ? 1 : 0,
                      (long)(serverApiLastOkMs() ? (millis() - serverApiLastOkMs()) / 1000UL : -1L));
    server.sendHeader("Cache-Control", "no-store");
    server.send(200, "application/json", fallback);
    (void)fl;
    return;
  }
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", json);
  uint32_t spent = millis() - statusT0;
  if (spent > statusMaxMs) statusMaxMs = spent;
  maxLoopGapMs = 0;   // report the worst stall since the previous read
}

static bool developerAuthorized() {
  if (developerSession == 0 || millis() - developerSessionSeenMs > DEVELOPER_SESSION_MS) return false;
  String cookie = server.header("Cookie");
  char expected[32];
  snprintf(expected, sizeof(expected), "leafdev=%08lx", (unsigned long)developerSession);
  if (cookie.indexOf(expected) < 0) return false;
  developerSessionSeenMs = millis();
  return true;
}

static bool requireDeveloperAuth() {
  if (developerAuthorized()) return true;
  server.send(401, "application/json", "{\"error\":\"unauthorized\"}");
  return false;
}

void handleDeveloperLogin() {
  if (!server.hasArg("password") || server.arg("password") != "1985") {
    delay(250);
    server.send(403, "application/json", "{\"error\":\"wrong_password\"}");
    return;
  }
  developerSession = esp_random();
  if (developerSession == 0) developerSession = 1;
  developerSessionSeenMs = millis();
  char cookie[80];
  snprintf(cookie, sizeof(cookie), "leafdev=%08lx; Path=/; HttpOnly; SameSite=Strict",
           (unsigned long)developerSession);
  server.sendHeader("Set-Cookie", cookie);
  server.send(200, "application/json", "{\"ok\":true}");
}

// Read-only VIN probe, started from the developer page. Answers "ok" and the
// VIN shows up in /api/status once (and if) the VCM replies.
void handleVinProbe() {
  if (!requireDeveloperAuth()) return;
  noteUserActivity();
  requestVinObdProbe();
  server.send(200, "application/json",
              "{\"ok\":true,\"probe\":\"obd09_02\",\"request\":\"0x7DF\",\"reply\":\"0x7E8\"}");
}

// Same probe from the diagnostics page: it is a read-only OBD-II request, so it
// does not need the developer password, only a POST.
void handleVinProbePublic() {
  noteUserActivity();
  requestVinObdProbe();
  server.send(200, "application/json", "{\"ok\":true,\"probe\":\"obd09_02\"}");
}

// --- history kept on the board -------------------------------------------
// Reads are harmless GETs. Writes (clearing history, rebooting) require the
// X-Requested-With header, which a cross-site form cannot set.
static bool sameOriginPost() {
  return server.method() == HTTP_POST && server.hasHeader("X-Requested-With");
}

void handleTripsList() {
  noteUserActivity();
  server.sendHeader("Cache-Control", "no-store");
  tripLogSendTrips();
}

void handleChargesList() {
  noteUserActivity();
  server.sendHeader("Cache-Control", "no-store");
  tripLogSendCharges();
}

void handleClimateList() {
  noteUserActivity();
  server.sendHeader("Cache-Control", "no-store");
  tripLogSendClimate();
}

void handleTripsClear() {
  if (!sameOriginPost()) {
    server.send(403, "application/json", "{\"error\":\"forbidden\"}");
    return;
  }
  noteUserActivity();
  tripLogClearTrips();
  serverApiNotifyHistoryClear("trips");
  server.send(200, "application/json", "{\"ok\":true}");
}

void handleChargesClear() {
  if (!sameOriginPost()) {
    server.send(403, "application/json", "{\"error\":\"forbidden\"}");
    return;
  }
  noteUserActivity();
  tripLogClearCharges();
  serverApiNotifyHistoryClear("charges");
  server.send(200, "application/json", "{\"ok\":true}");
}

void handleClimateClear() {
  if (!sameOriginPost()) {
    server.send(403, "application/json", "{\"error\":\"forbidden\"}");
    return;
  }
  noteUserActivity();
  tripLogClearKind("climate");
  serverApiNotifyHistoryClear("climate");
  server.send(200, "application/json", "{\"ok\":true}");
}

// Night window used by the board when it splits trip/charge energy. The app
// sends its tariff window here so the board and the phone agree.
void handleTariffSet() {
  if (!sameOriginPost()) {
    server.send(403, "application/json", "{\"error\":\"forbidden\"}");
    return;
  }
  int from = server.arg("from").toInt();
  int to = server.arg("to").toInt();
  if (from < 0 || from > 23 || to < 0 || to > 23) {
    server.send(400, "application/json", "{\"error\":\"bad_hours\"}");
    return;
  }
  double tariffDay = server.arg("day").toFloat();
  double tariffNight = server.arg("night").toFloat();
  if (!server.hasArg("day")) tariffDay = tripLogTariffDay();
  if (!server.hasArg("night")) tariffNight = tripLogTariffNight();
  noteUserActivity();
  tripLogSetTariff(tariffDay, tariffNight, (uint8_t)from, (uint8_t)to);
  server.send(200, "application/json", "{\"ok\":true}");
}

// Hidden maintenance button in the settings page. It needs a deliberate
// 3-second hold in the UI; the delay here lets the HTTP answer leave first.
void handleReboot() {
  if (!sameOriginPost()) {
    server.send(403, "application/json", "{\"error\":\"forbidden\"}");
    return;
  }
  noteUserActivity();
  Serial.println("### Reboot requested from settings page ###");
  rebootPendingAt = millis() + 1500;
  rebootPendingReason = 6;
  server.send(200, "application/json", "{\"ok\":true,\"reboot\":true}");
}

// Состояние связи: режим, канал, когда последний раз был успешный обмен
// с сервером. Отдельный лёгкий ответ, чтобы страница не зависела от /api/status.
void handleLinkStatus() {
  bool serverMode = (getRemoteTransport() == RemoteTransport::SERVER);
  unsigned long ok = serverApiLastOkMs();
  String out = "{\"mode\":\"";
  out += serverMode ? "server" : "local";
  out += "\",\"last_ok_s\":";
  out += ok ? String((millis() - ok) / 1000UL) : String(-1);
  out += ",\"status\":\"";
  out += serverApiStatusText();
  out += "\",\"server\":\"";
  out += serverApiBase();
  out += "\",\"wifi\":";
  out += (WiFi.status() == WL_CONNECTED) ? 1 : 0;
  out += ",\"lan\":\"";
  out += serverApiLanBase();
  out += "\",\"lan_on\":";
  out += serverApiLanActive() ? 1 : 0;
  out += ",\"rssi\":";
  out += String(WiFi.RSSI());
  out += ",\"modem_en\":";
  out += getModemEnable() ? 1 : 0;
  out += ",\"modem\":\"";
  out += modemGetStateStr();
  out += "\",\"apn\":\"";
  out += getModem800Apn();
  out += "\"}";
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", out);
}

// Modem diagnostics: POST запускает проверку в отдельной задаче, GET отдаёт
// результат. Read-only для машины, поэтому без пароля разработчика.
void handleModemProbeStart() {
  noteUserActivity();
  modemProbeStart();
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", "{\"started\":true}");
}

void handleModemProbe() {
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", modemProbeJson());
}

void handleModemPower() {
  if (!sameOriginPost()) {
    server.send(403, "application/json", "{\"error\":\"forbidden\"}");
    return;
  }
  noteUserActivity();
  modemProbePowerPulse();
  server.send(200, "application/json", "{\"ok\":true,\"pwrkey\":true}");
}

// Live CAN watch: one JSON row per identifier, updated in place on the board.
// The page polls this while the developer monitor is open.
void handleCanWatch() {
  if (!requireDeveloperAuth()) return;
  server.sendHeader("Cache-Control", "no-store");
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "application/json", "");
  char buf[192];
  server.sendContent("[");
  uint16_t count = canWatchCount();
  for (uint16_t i = 0; i < count; i++) {
    CanWatchRow row;
    if (!canWatchGet(i, &row)) continue;
    char hex[26];
    int pos = 0;
    for (uint8_t b = 0; b < row.dlc && pos < (int)sizeof(hex) - 3; b++) {
      pos += snprintf(hex + pos, sizeof(hex) - pos, "%02X ", row.data[b]);
    }
    if (pos > 0) hex[pos - 1] = '\0'; else hex[0] = '\0';
    snprintf(buf, sizeof(buf),
             "%s{\"b\":\"%c\",\"id\":%lu,\"dlc\":%u,\"d\":\"%s\",\"n\":%lu,\"ms\":%lu}",
             i ? "," : "", row.bus, (unsigned long)row.id, (unsigned)row.dlc, hex,
             (unsigned long)row.changes, (unsigned long)row.ageMs);
    server.sendContent(buf);
  }
  server.sendContent("]");
  server.sendContent("");
}

void handleCanWatchReset() {
  if (!requireDeveloperAuth()) return;
  canWatchReset();
  server.send(200, "application/json", "{\"ok\":true}");
}

// --- developer: armed frame replay ---------------------------------------
// Saved commands are stored in the browser. The board only sends them while
// the user explicitly armed replay for ten minutes, and only on CAR-CAN.
static unsigned long replayArmedUntilMs = 0;

static bool replayArmed() {
  return replayArmedUntilMs != 0 && (int32_t)(replayArmedUntilMs - millis()) > 0;
}

void handleReplayArm() {
  if (!requireDeveloperAuth()) return;
  replayArmedUntilMs = millis() + 10UL * 60UL * 1000UL;
  server.send(200, "application/json", "{\"ok\":true,\"minutes\":10}");
}

void handleReplayDisarm() {
  if (!requireDeveloperAuth()) return;
  replayArmedUntilMs = 0;
  server.send(200, "application/json", "{\"ok\":true}");
}

void handleReplaySend() {
  if (!requireDeveloperAuth()) return;
  if (!replayArmed()) {
    server.send(403, "application/json", "{\"error\":\"not_armed\"}");
    return;
  }
  if (!server.hasArg("id") || !server.hasArg("d")) {
    server.send(400, "application/json", "{\"error\":\"bad_request\"}");
    return;
  }
  uint32_t id = strtoul(server.arg("id").c_str(), nullptr, 16);
  if (id == 0 || id > 0x7FF) {
    server.send(400, "application/json", "{\"error\":\"bad_id\"}");
    return;
  }
  String hex = server.arg("d");
  hex.replace(" ", "");
  uint8_t data[8];
  uint8_t len = 0;
  for (size_t i = 0; i + 1 < hex.length() && len < 8; i += 2) {
    data[len++] = (uint8_t)strtoul(hex.substring(i, i + 2).c_str(), nullptr, 16);
  }
  if (len == 0) {
    server.send(400, "application/json", "{\"error\":\"empty\"}");
    return;
  }
  uint8_t repeats = 1;
  if (server.hasArg("n")) {
    long v = server.arg("n").toInt();
    if (v > 0 && v <= 20) repeats = (uint8_t)v;
  }
  uint16_t gap = 100;
  if (server.hasArg("gap")) {
    long v = server.arg("gap").toInt();
    if (v >= 20 && v <= 500) gap = (uint16_t)v;
  }
  uint8_t sent = 0;
  for (uint8_t i = 0; i < repeats; i++) {
    if (sendCANForced(id, data, len)) sent++;
    if (i + 1 < repeats) delay(gap);
  }
  char buf[96];
  snprintf(buf, sizeof(buf), "{\"ok\":true,\"sent\":%u,\"repeats\":%u,\"id\":\"0x%03lX\"}",
           (unsigned)sent, (unsigned)repeats, (unsigned long)id);
  server.send(200, "application/json", buf);
}

// --- TEST: head-unit button press (0x683) ----------------------------------
// From an external analysis: the AV screen reacts to steering-phone buttons as
// CAR-CAN frames 0x683, press 04 2x 20 0D 88 FF FF FF and release
// 04 4x 20 0D 08 FF FF FF, where x is a rolling counter nibble (1..7) that the
// head unit uses to reject stale repeats. This is a manual probe for that
// claim: it sends ONE press/release pair and reports what the bus accepted.
// Not in the command whitelist on purpose - the frame is unverified, so it is
// reachable only through this explicit developer action, never automatically.
static uint8_t avnRollCounter = 0;

// SimppeliTCU's proven DISMISS_NAG sequence (verified on a ZE1): press, press
// again, release - 100/50 ms apart - with the byte-1 high nibble counting 1..7
// and incremented before every frame. A single press/release used to be the
// best guess; this mirrors the firmware that actually worked on the car.
static bool sendAvnButtonPair() {
  bool ok = true;
  for (uint8_t i = 0; i < 3; i++) {
    avnRollCounter = avnRollCounter >= 7 ? 1 : avnRollCounter + 1;
    uint8_t rc = avnRollCounter;
    uint8_t data[8] = {0x04, (uint8_t)((i == 2 ? 0x40 : 0x20) | rc), 0x20, 0x0D,
                       (uint8_t)(i == 2 ? 0x08 : 0x88), 0xFF, 0xFF, 0xFF};
    ok = sendCANForced(0x683, data, 8) && ok;
    if (i < 2) delay(i == 0 ? 100 : 50);
  }
  Serial.printf("[test] 0x683 press/press/release, rc ended at %u, ok=%d\n",
                (unsigned)avnRollCounter, ok);
  return ok;
}

void handleTestAvn() {
  // The frame is unverified, so it stays behind the same developer gate as the
  // replay tool: a random page or a spoofed POST cannot put it on the bus.
  if (!requireDeveloperAuth()) return;
  noteUserActivity();
  char buf[96];
  snprintf(buf, sizeof(buf), "{\"ok\":%s,\"counter\":%u}",
           sendAvnButtonPair() ? "true" : "false", (unsigned)avnRollCounter);
  server.send(200, "application/json", buf);
}

void handleCanLogStatus() {
  if (!requireDeveloperAuth()) return;
  char files[900];
  canLoggerFilesJson(files, sizeof(files));
  char json[1300];
  snprintf(json, sizeof(json),
           "{\"recording\":%s,\"auto\":%s,\"full\":%s,\"available\":%s,\"frames\":%lu,"
           "\"session_bytes\":%lu,\"pending\":%lu,\"capacity\":%lu,"
           "\"free\":%lu,\"total\":%lu,\"files\":%s}",
           canLoggerIsRecording() ? "true" : "false", canLoggerIsAuto() ? "true" : "false",
           canLoggerIsFull() ? "true" : "false",
           canLoggerHasLog() ? "true" : "false",
           (unsigned long)canLoggerCount(), (unsigned long)canLoggerSessionBytes(),
           (unsigned long)canLoggerPendingCount(), (unsigned long)canLoggerCapacity(),
           (unsigned long)canLoggerFreeBytes(), (unsigned long)canLoggerTotalBytes(),
           files);
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", json);
}

void handleCanLogStart() {
  if (!requireDeveloperAuth()) return;
  noteUserActivity();
  if (!canLoggerStart()) {
    server.send(507, "application/json", "{\"error\":\"no_memory\"}");
    return;
  }
  Serial.println("### Web CAN logging started ###");
  server.send(200, "application/json", "{\"ok\":true}");
}

void handleCanLogStop() {
  if (!requireDeveloperAuth()) return;
  noteUserActivity();
  canLoggerStop();
  Serial.println("### Web CAN logging stopped ###");
  server.send(200, "application/json", "{\"ok\":true}");
}

void handleCanLogClear() {
  if (!requireDeveloperAuth()) return;
  noteUserActivity();
  canLoggerClear();
  server.send(200, "application/json", "{\"ok\":true}");
}

void handleCanLogDownload() {
  if (!requireDeveloperAuth()) return;
  canLoggerSendDownload();
}

// ---------- OTA ----------
bool otaInProgress = false;

// Deferred "update from the server" request from the net page. The download
// runs in loop() after the HTTP response has been flushed: flashFromUrl()
// blocks and reboots the board, so it must not run inside the handler.
static unsigned long serverFwUpdateAtMs = 0;

void handleServerFirmwareUpdate() {
  if (otaInProgress || serverFwUpdateAtMs != 0) {
    server.send(409, "application/json", "{\"error\":\"busy\"}");
    return;
  }
  serverFwUpdateAtMs = millis() + 1500UL;
  server.send(200, "application/json", "{\"ok\":true,\"note\":\"downloading\"}");
}

// Last time an upload chunk arrived. The supervisor uses it to break out of a
// dead transfer: when a client vanishes mid-upload the web server can keep the
// main loop blocked for 10-12 minutes waiting on the half-open socket, and the
// board looks offline for that whole time.
static volatile uint32_t otaLastProgressMs = 0;
bool arduinoOtaBegun = false;
static volatile uint32_t loopHeartbeatMs = 0;
static volatile bool setupComplete = false;

static void loopSupervisorTask(void*) {
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(5000));
    if (!setupComplete) continue;
    if (otaInProgress) {
      // A client that disappears mid-upload (weak link) leaves the web server
      // waiting on a half-open socket, which stalls the loop for minutes and
      // makes the board unreachable. Reboot instead: the running image is
      // untouched because Update.end() was never reached.
      if (otaLastProgressMs != 0 && millis() - otaLastProgressMs > 120000UL) {
        Serial.println("### Supervisor: OTA stalled for 2 min, rebooting ###");
        recordSoftwareRestart(3);
        delay(100);
        ESP.restart();
      }
      continue;
    }
    uint32_t heartbeat = loopHeartbeatMs;
    if (heartbeat != 0 && millis() - heartbeat > 90000UL) {
      Serial.println("### Supervisor: main loop stalled, rebooting ###");
      recordSoftwareRestart(1);
      delay(100);
      ESP.restart();
    }
    // TLS briefly consumes tens of KB. On the live T-2CAN the heap fell to
    // 16 KB and recovered to 60 KB in under 12 seconds. Three 5-second
    // samples can therefore reboot the board in the middle of a trip even
    // though there is no persistent leak. Reboot only after a full minute of
    // continuously low heap; retain recovery for a genuine leak/stuck TLS.
    uint32_t freeHeap = ESP.getFreeHeap();
    static uint32_t lowHeapSinceMs = 0;
    if (freeHeap < 25000UL) {
      if (lowHeapSinceMs == 0) lowHeapSinceMs = millis();
      if (millis() - lowHeapSinceMs >= 60000UL) {
        Serial.printf("### Supervisor: heap below 25 KB for 60 s (free=%u, max_alloc=%u), rebooting ###\n",
                      (unsigned)freeHeap, (unsigned)ESP.getMaxAllocHeap());
        recordSoftwareRestart(5);
        delay(100);
        ESP.restart();
      }
    } else {
      if (lowHeapSinceMs != 0) {
        Serial.printf("[heap] recovered to %u bytes after %lu s\n", (unsigned)freeHeap,
                      (unsigned long)((millis() - lowHeapSinceMs) / 1000UL));
      }
      lowHeapSinceMs = 0;
    }
  }
}

void handleOtaPage() {
  String html;
  html.reserve(1600);
  html += "<!doctype html><html lang='ru'><head><meta charset='utf-8'>";
  html += "<meta name='viewport' content='width=device-width,initial-scale=1'>";
  html += "<title>Обновление прошивки</title></head>";
  html += "<body style='font-family:-apple-system,Segoe UI,Roboto,Arial;text-align:center;margin:0;padding:24px;background:#f2f2f7;color:#1c1c1e'>";
  html += "<h1 style='font-size:20px'>Обновление прошивки</h1>";
  html += "<p style='font-size:14px;color:#6b7280'>Установлено: <b style='color:#1c1c1e'>";
  html += LEAF_FIRMWARE_VERSION;
  html += "</b></p>";
  html += "<p style='font-size:14px'>Выберите файл <b>.bin</b>, собранный через Arduino CLI</p>";
  html += "<form method='POST' action='/ota_update' enctype='multipart/form-data' style='margin:20px auto;max-width:340px'>";
  html += "<input type='file' name='firmware' accept='.bin' required style='width:100%;margin-bottom:16px'>";
  html += "<input type='submit' value='Прошить' style='padding:14px 40px;font-size:16px;background:#40a0da;color:#fff;border:none;border-radius:10px'>";
  html += "</form>";
  html += "<p id='st' style='color:#6b7280;font-size:13px'>Не выключайте плату во время прошивки</p>";
  html += "<script>document.forms[0].onsubmit=function(){document.getElementById('st').textContent='РРґС‘С‚ РїСЂРѕС€РёРІРєР°, РїРѕРґРѕР¶РґРёС‚РµвЂ¦';};</script>";
  html += "<p style='color:#8e8e93;font-size:12px;max-width:340px;margin:16px auto'>После успешной прошивки плата перезагрузится сама.</p>";
  html += "</body></html>";
  server.send(200, "text/html; charset=utf-8", html);
}


void handleOtaUpload() {
  HTTPUpload& upload = server.upload();
  if (upload.status == UPLOAD_FILE_START) {
    otaInProgress = true;
    otaLastProgressMs = millis();
    Serial.printf("### OTA upload start: %s ###\n", upload.filename.c_str());
    // A TLS connect that started just before the upload blocks the main loop
    // for its whole timeout (~30 s at -90 dBm). During that stall the upload
    // reader gets no data, the server gives up, and the transfer dies at a
    // random offset. Abort the remote links outright instead of waiting.
    if (!Update.begin(UPDATE_SIZE_UNKNOWN)) {
      Update.printError(Serial);
    }
  } else if (upload.status == UPLOAD_FILE_WRITE) {
    otaLastProgressMs = millis();
    gLoopBeat++;
    loopHeartbeatMs = millis();
    if (Update.write(upload.buf, upload.currentSize) != upload.currentSize) {
      Update.printError(Serial);
    }
  } else if (upload.status == UPLOAD_FILE_END) {
    if (Update.end(true)) {
      Serial.printf("### OTA success: %u bytes ###\n", upload.totalSize);
    } else {
      Update.printError(Serial);
    }
    otaInProgress = false;
    otaLastProgressMs = 0;
  } else if (upload.status == UPLOAD_FILE_ABORTED) {
    Update.abort();
    otaInProgress = false;
    otaLastProgressMs = 0;
    Serial.println("### OTA aborted ###");
  }
}

void handleOtaResult() {
  if (Update.hasError()) {
    server.send(500, "text/plain", "Update failed — смотрите /ota или serial-лог");
  } else {
    server.send(200, "text/plain", "OK, перезагрузка…");
    rebootPendingAt = millis() + 1500;
    rebootPendingReason = 2;
  }
}

void setupArduinoOTA() {
  ArduinoOTA.setHostname(getHostName());
  ArduinoOTA.onStart([]() {
    otaInProgress = true;
    Serial.println("### ArduinoOTA start ###");
  });
  ArduinoOTA.onEnd([]() {
    otaInProgress = false;
    Serial.println("\n### ArduinoOTA end ###");
  });
  ArduinoOTA.onProgress([](unsigned int progress, unsigned int total) {
    static int lastPct = -1;
    int pct = (int)(progress * 100 / total);
    if (pct != lastPct) {
      lastPct = pct;
      Serial.printf("ArduinoOTA %d%%\n", pct);
    }
  });
  ArduinoOTA.onError([](ota_error_t error) {
    otaInProgress = false;
    Serial.printf("### ArduinoOTA error %u ###\n", error);
  });
  ArduinoOTA.begin();
  arduinoOtaBegun = true;
  Serial.print("ArduinoOTA ready: ");
  Serial.println(ArduinoOTA.getHostname());
}

void handleSettings() {
  const char* result = server.hasArg("saved") ? "Сохранено." : nullptr;
  sendSettingsPage(server, result);
}

void handleSettingsSave() {
  Serial.println("### Settings saved via Web UI ###");

  int remoteMode = server.arg("remote_mode").toInt();
  if (remoteMode >= 0 && remoteMode <= 1) {
    setRemoteTransport(static_cast<RemoteTransport>(remoteMode));
  }

  // Wi-Fi networks are edited through /api/wifi/nets* (add / change / delete),
  // so the form below only carries the access point and the board name.

  // Wi-Fi AP (empty SSID = AP disabled)
  String apSsid = server.arg("ap_ssid");
  apSsid.trim();
  setApSSID(apSsid.c_str());
  if (server.hasArg("ap_password") && server.arg("ap_password").length() > 0) {
    ConfigStatus apPassStatus = setApPassword(server.arg("ap_password").c_str());
    if (apPassStatus != ConfigStatus::OK) {
      Serial.println("AP password rejected (must be >= 8 chars), keeping previous");
    }
  }

  // Name the board answers to on the network (leaf.local).
  if (server.hasArg("host_name")) {
    String host = server.arg("host_name");
    host.trim();
    if (host.length() > 0) setHostName(host.c_str());
  }

  setLockingEnabled(server.hasArg("locking_enabled"));

  setSleepEnabled(server.hasArg("sleep_enable"));
  setUdsEnabled(server.hasArg("uds_enable"));
  setUdsTpmsEnabled(server.hasArg("uds_tpms"));
  int sah = server.arg("sleep_after_h").toInt();
  if (sah >= 1 && sah <= 168) setSleepAfterHours(sah);
  int wfm = server.arg("wake_fast_min").toInt();
  if (wfm >= 1 && wfm <= 1440) setWakeFastMinutes(wfm);
  int wsm = server.arg("wake_slow_min").toInt();
  if (wsm >= 1 && wsm <= 1440) setWakeSlowMinutes(wsm);

  // The checkbox used to be named after the SIM800 module, so saving the page
  // with an A7670 selected switched the modem off. It is now a plain "modem"
  // switch; the old name is still accepted from a cached page.
  bool m800 = server.hasArg("modem_enable") || server.hasArg("modem_sim800");
  setModemEnable(m800);
  // Modem type is no longer forced to SIM800 here: the settings page's full
  // list can select A7670, and saving the older sections used to reset it.
  int pwr = server.arg("modem_pwrkey").toInt();
  if (pwr >= 0 && pwr <= 48) setModemPwrKey(pwr);
  // 0 = без лимита, иначе 1..10240 МБ в месяц.
  if (server.hasArg("sim_limit_mb")) {
    int simMb = server.arg("sim_limit_mb").toInt();
    if (setSimTrafficLimitMb(simMb) == ConfigStatus::OK) simTrafficRefresh();
  }
  if (server.hasArg("modem7670_apn") || server.hasArg("modem7670_gps")) {
    setModem7670Gps(server.hasArg("modem7670_gps"));
  }
  setModemCallEnabled(server.hasArg("modem_call_enabled") ||
                      server.hasArg("modem_call_enable"));
  for (uint8_t i = 0; i < 5; i++) {
    String key = "modem_call_num" + String(i + 1);
    String number = server.arg(key);
    number.trim();
    setModemCallNumber(i, number.c_str());
  }

  // Charge limit from the web form (0 = off, else 70..95)
  if (server.hasArg("charge_limit_pct")) {
    int lim = server.arg("charge_limit_pct").toInt();
    if (lim != 0 && (lim < 70 || lim > 95)) {
      Serial.printf("Settings: charge_limit_pct %d rejected (0 or 70..95)\n", lim);
    } else {
      setChargeLimitPct(lim);
    }
  }

  String m800Apn = server.arg("modem800_apn");
  m800Apn.trim();
  setModem800Apn(m800Apn.c_str());
  // Выбор готового APN: у Tele2 логина и пароля нет, поэтому выбранный пресет
  // должен стирать сохранённые значения, а не оставлять их от прежнего оператора.
  if (server.hasArg("modem800_preset") && server.arg("modem800_preset").length() > 0) {
    setModem800User("");
    setModem800Pass("");
  }
  String m800User = server.arg("modem800_user");
  m800User.trim();
  if (m800User.length() > 0) setModem800User(m800User.c_str());
  if (server.hasArg("modem800_pass") && server.arg("modem800_pass").length() > 0) {
    setModem800Pass(server.arg("modem800_pass").c_str());
  }
  // The A7670 block is not on the board's page: a form without these fields
  // must leave them alone, not wipe what the server UI has set.

  // Tariff lives on the board so it survives a different browser/origin.
  if (server.hasArg("tariff_day") || server.hasArg("night_from")) {
    tripLogSetTariff(
        server.arg("tariff_day").toFloat(),
        server.arg("tariff_night").toFloat(),
        (uint8_t)server.arg("night_from").toInt(),
        (uint8_t)server.arg("night_to").toInt());
  }

  Serial.print(" ap_ssid=");
  Serial.println(getApSSID());

  // Applied live. A reboot used to follow every save, which cost 30+ s of an
  // unreachable board and made leaving the settings page look like a crash.
  applyNetworkSettingsNow();
  server.sendHeader("Location", "/settings?saved=1");
  server.send(303);
}

// Narrow endpoint for provisioning extra saved networks without submitting the
// full settings form (where absent checkboxes intentionally mean "disabled").
// Kept for the Android app: the SSIDs it sends are added to the network list,
// duplicates are ignored, and nothing restarts the board.
void handleWifiProfilesSave() {
  bool changed = false;
  for (uint8_t profile = 2; profile <= 3; profile++) {
    String suffix = String(profile);
    String ssidKey = "wifi_ssid" + suffix;
    String passwordKey = "wifi_password" + suffix;
    if (!server.hasArg(ssidKey)) continue;
    String ssid = server.arg(ssidKey);
    ssid.trim();
    if (ssid.length() == 0) continue;
    String pass = server.hasArg(passwordKey) ? server.arg(passwordKey) : String("");
    int existing = wifiNetsFindSsid(ssid.c_str());
    if (existing >= 0) {
      if (pass.length() > 0 &&
          wifiNetsUpdate((uint8_t)existing, nullptr, ssid.c_str(), pass.c_str())) {
        changed = true;
      }
    } else if (wifiNetsAdd(nullptr, ssid.c_str(), pass.c_str())) {
      changed = true;
    }
  }
  if (changed && !wifiNetsSave()) {
    server.send(500, "application/json", "{\"ok\":false,\"error\":\"storage_full\"}");
    return;
  }
  applyNetworkSettingsNow();
  server.send(200, "application/json", "{\"ok\":true,\"rebooting\":false}");
}

// --- JSON config API for the native app -------------------------------------
// The web form is the only writer of settings so far; the Android app needs
// the same fields without a browser. GET returns the current values (passwords
// only as *_set booleans), POST accepts any subset of them. Semantics mirror
// handleSettingsSave: empty password = keep, empty wifi_ssid = STA off, and a
// deferred reboot 2 s later so Wi-Fi/AP changes take effect.

// Minimal flat-JSON reader: finds "key" and copies its value (string, number,
// bool) into out. No nesting is used by this API.
static bool jsonFindValue(const String& body, const char* key, String& out) {
  String needle = String("\"") + key + "\"";
  int pos = 0;
  while ((pos = body.indexOf(needle, pos)) >= 0) {
    int i = pos + needle.length();
    while (i < (int)body.length() && (body[i] == ' ' || body[i] == '\t')) i++;
    if (i >= (int)body.length() || body[i] != ':') { pos += 1; continue; }
    i++;
    while (i < (int)body.length() && (body[i] == ' ' || body[i] == '\t')) i++;
    if (i >= (int)body.length()) return false;
    out = "";
    if (body[i] == '"') {
      i++;
      while (i < (int)body.length()) {
        char c = body[i];
        if (c == '\\' && i + 1 < (int)body.length()) {
          char n = body[i + 1];
          out += (n == 'n') ? '\n' : (n == 't') ? '\t' : n;
          i += 2;
          continue;
        }
        if (c == '"') { return true; }
        out += c;
        i++;
      }
      return false;  // unterminated string
    }
    while (i < (int)body.length() && body[i] != ',' && body[i] != '}') {
      out += body[i];
      i++;
    }
    out.trim();
    return true;
  }
  return false;
}

static bool jsonHas(const String& body, const char* key) {
  String v;
  return jsonFindValue(body, key, v);
}

static bool jsonStr(const String& body, const char* key, String& out) {
  return jsonFindValue(body, key, out);
}

static bool jsonBool(const String& body, const char* key, bool& out) {
  String v;
  if (!jsonFindValue(body, key, v)) return false;
  out = (v == "true" || v == "1");
  return true;
}

static bool jsonInt(const String& body, const char* key, long& out) {
  String v;
  if (!jsonFindValue(body, key, v)) return false;
  out = strtol(v.c_str(), nullptr, 10);
  return true;
}

// ---- Saved Wi-Fi networks (the settings page edits this list) ------------
// SSIDs are free text and may contain quotes or backslashes, which would
// break the JSON and make the whole settings section fail to load.
static String jsonEscapeStr(const char* s) {
  String out;
  for (const char* p = s ? s : ""; *p; p++) {
    unsigned char c = (unsigned char)*p;
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) {
          char hex[7];
          snprintf(hex, sizeof(hex), "\\u%04x", c);
          out += hex;
        } else {
          out += (char)c;
        }
    }
  }
  return out;
}

// GET: the whole list, plus the network the board is on right now. The
// password is never sent out; only a flag says whether one is stored.
void handleWifiNetsGet() {
  noteUserActivity();
  String out = "{\"count\":";
  out += String((int)wifiNetsCount());
  out += ",\"max\":";
  out += String(WIFI_NET_MAX);
  out += ",\"current\":\"";
  out += (WiFi.status() == WL_CONNECTED) ? WiFi.SSID() : String("");
  out += "\",\"ip\":\"";
  out += (WiFi.status() == WL_CONNECTED) ? WiFi.localIP().toString() : String("");
  out += "\",\"nets\":[";
  for (uint8_t i = 0; i < wifiNetsCount(); i++) {
    if (i) out += ",";
    out += "{\"i\":";
    out += String((int)i);
    out += ",\"name\":\"";
    out += jsonEscapeStr(wifiNetsName(i));
    out += "\",\"ssid\":\"";
    out += jsonEscapeStr(wifiNetsSsid(i));
    out += "\",\"pass_set\":";
    out += strlen(wifiNetsPass(i)) > 0 ? "true" : "false";
    out += ",\"active\":";
    out += (WiFi.status() == WL_CONNECTED &&
            !strcmp(wifiNetsSsid(i), WiFi.SSID().c_str())) ? "true" : "false";
    out += "}";
  }
  out += "]}";
  server.send(200, "application/json", out);
}

// POST: add one network. Body is JSON {"name":..,"ssid":..,"pass":..}.
void handleWifiNetsAdd() {
  if (!sameOriginPost()) {
    server.send(403, "application/json", "{\"error\":\"forbidden\"}");
    return;
  }
  noteUserActivity();
  String body = server.hasArg("plain") ? server.arg("plain") : String("");
  String name, ssid, pass;
  if (!jsonStr(body, "ssid", ssid)) {
    server.send(400, "application/json", "{\"ok\":false,\"error\":\"no_ssid\"}");
    return;
  }
  ssid.trim();
  jsonStr(body, "name", name);
  name.trim();
  jsonStr(body, "pass", pass);
  if (wifiNetsFindSsid(ssid.c_str()) >= 0) {
    server.send(409, "application/json", "{\"ok\":false,\"error\":\"duplicate\"}");
    return;
  }
  if (!wifiNetsAdd(name.c_str(), ssid.c_str(), pass.c_str())) {
    server.send(400, "application/json",
                "{\"ok\":false,\"error\":\"full_or_invalid\"}");
    return;
  }
  if (!wifiNetsSave()) {
    server.send(500, "application/json", "{\"ok\":false,\"error\":\"storage_full\"}");
    return;
  }
  applyNetworkSettingsNow();
  server.send(200, "application/json", "{\"ok\":true,\"rebooting\":false}");
}

// POST: change one entry in place. Body {"i":..,"name":..,"ssid":..,
// "pass":..} with an empty pass meaning "keep the stored password".
void handleWifiNetsUpdate() {
  if (!sameOriginPost()) {
    server.send(403, "application/json", "{\"error\":\"forbidden\"}");
    return;
  }
  noteUserActivity();
  String body = server.hasArg("plain") ? server.arg("plain") : String("");
  long idx = -1;
  if (!jsonInt(body, "i", idx) || idx < 0 || idx >= wifiNetsCount()) {
    server.send(400, "application/json", "{\"ok\":false,\"error\":\"bad_index\"}");
    return;
  }
  String name, ssid, pass;
  jsonStr(body, "name", name);
  name.trim();
  jsonStr(body, "ssid", ssid);
  ssid.trim();
  jsonStr(body, "pass", pass);
  const char* keepSsid = ssid.length() ? ssid.c_str() : wifiNetsSsid((uint8_t)idx);
  const char* keepPass = pass.length() ? pass.c_str() : wifiNetsPass((uint8_t)idx);
  if (!wifiNetsUpdate((uint8_t)idx, name.c_str(), keepSsid, keepPass)) {
    server.send(400, "application/json", "{\"ok\":false,\"error\":\"invalid_or_duplicate\"}");
    return;
  }
  if (!wifiNetsSave()) {
    server.send(500, "application/json", "{\"ok\":false,\"error\":\"storage_full\"}");
    return;
  }
  applyNetworkSettingsNow();
  server.send(200, "application/json", "{\"ok\":true,\"rebooting\":false}");
}

// POST: drop one entry. Body {"i":..}.
void handleWifiNetsRemove() {
  if (!sameOriginPost()) {
    server.send(403, "application/json", "{\"error\":\"forbidden\"}");
    return;
  }
  noteUserActivity();
  String body = server.hasArg("plain") ? server.arg("plain") : String("");
  long idx = -1;
  if (!jsonInt(body, "i", idx) || idx < 0 || idx >= wifiNetsCount()) {
    server.send(400, "application/json", "{\"ok\":false,\"error\":\"bad_index\"}");
    return;
  }
  wifiNetsRemove((uint8_t)idx);
  if (!wifiNetsSave()) {
    server.send(500, "application/json", "{\"ok\":false,\"error\":\"storage_full\"}");
    return;
  }
  applyNetworkSettingsNow();
  server.send(200, "application/json", "{\"ok\":true,\"rebooting\":false}");
}


static bool jsonFloat(const String& body, const char* key, float& out) {
  String v;
  if (!jsonFindValue(body, key, v)) return false;
  out = strtof(v.c_str(), nullptr);
  return true;
}

void handleApiConfigGet() {
  String out;
  out.reserve(9000);
  out += "{\"fw\":\""; out += LEAF_FIRMWARE_VERSION;
  out += "\",\"board\":\""; out += BOARD_NAME;
  out += "\",\"server_base\":\""; out += serverApiBase();
  out += "\",\"remote_mode\":"; out += String((int)getRemoteTransport());
  // The app still shows three network slots; they are the first three entries
  // of the saved-network list, which the board page can extend to 30.
  out += ",\"wifi_ssid\":\""; out += jsonEscapeStr(wifiNetsSsid(0));
  out += "\",\"wifi_password_set\":"; out += strlen(wifiNetsPass(0)) > 0 ? "true" : "false";
  out += ",\"wifi_ssid2\":\""; out += jsonEscapeStr(wifiNetsSsid(1));
  out += "\",\"wifi_password2_set\":"; out += strlen(wifiNetsPass(1)) > 0 ? "true" : "false";
  out += ",\"wifi_ssid3\":\""; out += jsonEscapeStr(wifiNetsSsid(2));
  out += "\",\"wifi_password3_set\":"; out += strlen(wifiNetsPass(2)) > 0 ? "true" : "false";
  out += ",\"wifi_nets\":"; out += String((int)wifiNetsCount());
  out += ",\"ap_ssid\":\""; out += getApSSID();
  out += "\",\"ap_password_set\":"; out += strlen(getApPassword()) > 0 ? "true" : "false";
  out += ",\"host_name\":\""; out += getHostName();
  out += "\",\"locking_enabled\":"; out += getLockingEnabled() ? "true" : "false";
  out += ",\"sleep_enable\":"; out += getSleepEnabled() ? "true" : "false";
  out += ",\"uds_enable\":"; out += getUdsEnabled() ? "true" : "false";
  out += ",\"uds_tpms\":"; out += getUdsTpmsEnabled() ? "true" : "false";
  out += ",\"sleep_after_h\":"; out += String(getSleepAfterHours());
  out += ",\"wake_fast_min\":"; out += String(getWakeFastMinutes());
  out += ",\"wake_slow_min\":"; out += String(getWakeSlowMinutes());
  out += ",\"tz_offset\":"; out += String(getTzOffset());
  out += ",\"charge_limit_pct\":"; out += String(getChargeLimitPct());
  out += ",\"tariff_day\":"; out += String(tripLogTariffDay(), 2);
  out += ",\"tariff_night\":"; out += String(tripLogTariffNight(), 2);
  out += ",\"night_from\":"; out += String((int)tripLogNightFrom());
  out += ",\"night_to\":"; out += String((int)tripLogNightTo());
  out += ",\"ui_lite\":"; out += getUiLite() ? "true" : "false";
  out += ",\"vehicle_profile\":"; out += String(getVehicleProfile());
  out += ",\"profile\":\""; out += leafProfileName();
  out += "\",\"profile_mode\":\""; out += leafProfileModeName();
  out += "\"";
  out += ",\"modem_enable\":"; out += getModemEnable() ? "true" : "false";
  out += ",\"modem800_apn\":\""; out += getModem800Apn();
  out += "\",\"modem800_user\":\""; out += getModem800User();
  out += "\",\"modem800_pass_set\":"; out += strlen(getModem800Pass()) > 0 ? "true" : "false";
  out += ",\"sim_limit_mb\":"; out += String(getSimTrafficLimitMb());
  out += ",\"sim_month_mb\":"; out += String(simTrafficInfo().monthMb, 2);
  out += ",\"sim_blocked\":"; out += simTrafficBlocked() ? "true" : "false";
  // The board's own description of every setting, so the settings page can
  // render the same list the server shows instead of a second hand-written
  // form that always lagged behind. Keys above stay for older clients.
  out += ',';
  cfgSchemaJson(out);
  out += ',';
  cfgGroupsJson(out);
  out += ',';
  cfgValuesJson(out);
  out += "}";
  // the endpoint still returns 200. An odd quote count means malformed —
  // answer with a small valid object instead of poisoning the app.
  {
    int quotes = 0;
    for (size_t i = 0; i < out.length(); i++) {
      if (out[i] == '"') quotes++;
    }
    if (quotes % 2 != 0) {
      Serial.printf("### /api/config JSON malformed (%d quotes) - sending fallback ###\n", quotes);
      out = "{\"fw\":\"";
      out += LEAF_FIRMWARE_VERSION;
      out += "\",\"error\":\"config_json_malformed\"}";
    }
  }
  server.send(200, "application/json", out);
}

void handleApiConfigSave() {
  if (!server.hasArg("plain")) {
    server.send(400, "application/json", "{\"ok\":false,\"error\":\"no_body\"}");
    return;
  }
  String body = server.arg("plain");
  Serial.println("### Settings saved via app JSON API ###");

  // One setting at a time from the settings page:
  // {"key":"ap_ssid","value":"Leaf"}. This is the same dispatcher the server
  // uses, so a single table decides what every key means on both paths.
  if (jsonHas(body, "key") && jsonHas(body, "value")) {
    serverApiApplyConfig(body.c_str());
    server.send(200, "application/json", "{\"ok\":true,\"rebooting\":false}");
    return;
  }
  bool noReboot = false;
  jsonBool(body, "no_reboot", noReboot);  // optional: apply without restarting

  String s;
  long n;
  bool b;
  float f;

  if (jsonHas(body, "remote_mode") && jsonInt(body, "remote_mode", n) && n >= 0 && n <= 2) {
    setRemoteTransport(static_cast<RemoteTransport>(n));
  }

  // The Android app still sends the three legacy profile fields. They are
  // upserted into the saved-network list so both UIs write one store.
  bool netsChanged = false;
  if (jsonStr(body, "wifi_ssid", s)) { s.trim(); if (s.length()) netsChanged |= wifiNetsUpsert(s.c_str(), nullptr); }
  if (jsonStr(body, "server_base", s)) {
    s.trim();
    if (s.length() > 0) {
      if (s.endsWith("/")) s.remove(s.length() - 1);
      serverApiSetBase(s.c_str());
    }
  }
  if (jsonStr(body, "lan_base", s)) {
    // "" или "off" выключают домашний обход TLS, "http://ip:port" включают.
    s.trim();
    serverApiSetLan((s == "off") ? "" : s.c_str());
  }
  if (jsonStr(body, "wifi_password", s) && s.length() > 0) {
    // Password for the first saved network (the app sends it with wifi_ssid).
    if (wifiNetsCount() > 0) netsChanged |= wifiNetsUpdate(0, nullptr, wifiNetsSsid(0), s.c_str());
  }
  if (jsonStr(body, "wifi_ssid2", s)) { s.trim(); if (s.length()) netsChanged |= wifiNetsUpsert(s.c_str(), nullptr); }
  if (jsonStr(body, "wifi_ssid3", s)) { s.trim(); if (s.length()) netsChanged |= wifiNetsUpsert(s.c_str(), nullptr); }

  if (jsonStr(body, "ap_ssid", s)) { s.trim(); setApSSID(s.c_str()); }
  if (jsonStr(body, "ap_password", s) && s.length() > 0) {
    if (setApPassword(s.c_str()) != ConfigStatus::OK) {
      Serial.println("AP password rejected (must be >= 8 chars), keeping previous");
    }
  }
  if (jsonStr(body, "host_name", s)) { s.trim(); if (s.length() > 0) setHostName(s.c_str()); }

  if (jsonBool(body, "locking_enabled", b)) setLockingEnabled(b);
  if (jsonBool(body, "ui_lite", b)) setUiLite(b);

  if (jsonBool(body, "sleep_enable", b)) setSleepEnabled(b);
  if (jsonBool(body, "uds_enable", b)) {
    setUdsEnabled(b);
    Serial.printf("[uds] Tier-1 polling %s\n", b ? "enabled" : "disabled");
  }
  if (jsonBool(body, "uds_tpms", b)) {
    setUdsTpmsEnabled(b);
    Serial.printf("[uds] TPMS DIDs %s\n", b ? "enabled" : "disabled");
  }
  if (jsonInt(body, "sleep_after_h", n) && n >= 1 && n <= 168) setSleepAfterHours((int)n);
  if (jsonInt(body, "wake_fast_min", n) && n >= 1 && n <= 1440) setWakeFastMinutes((int)n);
  if (jsonInt(body, "wake_slow_min", n) && n >= 1 && n <= 1440) setWakeSlowMinutes((int)n);
  if (jsonInt(body, "tz_offset", n)) setTzOffset((int)n);
  if (jsonInt(body, "charge_limit_pct", n)) {
    if (n != 0 && (n < 70 || n > 95)) {
      Serial.printf("Config: charge_limit_pct %ld rejected (0 or 70..95)\n", n);
    } else {
      setChargeLimitPct((int)n);
    }
  }

  if (jsonHas(body, "tariff_day") || jsonHas(body, "night_from")) {
    float day = (float)tripLogTariffDay(), night = (float)tripLogTariffNight();
    uint8_t from = tripLogNightFrom(), to = tripLogNightTo();
    if (jsonFloat(body, "tariff_day", f)) day = f;
    if (jsonFloat(body, "tariff_night", f)) night = f;
    if (jsonInt(body, "night_from", n) && n >= 0 && n <= 23) from = (uint8_t)n;
    if (jsonInt(body, "night_to", n) && n >= 0 && n <= 23) to = (uint8_t)n;
    tripLogSetTariff(day, night, from, to);
  }

  if (jsonBool(body, "modem_enable", b)) setModemEnable(b);
  if (jsonStr(body, "modem800_apn", s)) { s.trim(); setModem800Apn(s.c_str()); }
  if (jsonStr(body, "modem800_user", s)) { s.trim(); if (s.length() > 0) setModem800User(s.c_str()); }
  if (jsonStr(body, "modem800_pass", s) && s.length() > 0) setModem800Pass(s.c_str());
  if (jsonInt(body, "sim_limit_mb", n) && n >= 0 && n <= 10240) {
    if (setSimTrafficLimitMb((int)n) == ConfigStatus::OK) simTrafficRefresh();
  }

  // Wi-Fi networks (1..3): empty SSID/passwords change nothing.
  if (jsonStr(body, "ssid", s)) { s.trim(); if (s.length() > 0) netsChanged |= wifiNetsUpsert(s.c_str(), nullptr); }
  if (jsonStr(body, "password", s) && s.length() > 0 && wifiNetsCount() > 0) {
    netsChanged |= wifiNetsUpdate(0, nullptr, wifiNetsSsid(0), s.c_str());
  }
  if (jsonStr(body, "ssid2", s)) { s.trim(); if (s.length() > 0) netsChanged |= wifiNetsUpsert(s.c_str(), nullptr); }
  if (jsonStr(body, "ssid3", s)) { s.trim(); if (s.length() > 0) netsChanged |= wifiNetsUpsert(s.c_str(), nullptr); }

  if (netsChanged && !wifiNetsSave()) {
    server.send(500, "application/json", "{\"ok\":false,\"error\":\"storage_full\"}");
    return;
  }

  // Applied live: the radio picks up the access point, the name and the saved
  // networks without a restart. noReboot is kept in the request only for
  // compatibility with the Android app; the board no longer reboots itself
  // after a save, because that looked like a crash and cost 30+ s offline.
  (void)noReboot;
  applyNetworkSettingsNow();
  server.send(200, "application/json", "{\"ok\":true,\"rebooting\":false}");
}

void handleCarAwake() {
  noteCarActivity();
  carIsAwake = true;
}

void handleChargerStatus(bool isCharging, ChargerState state) {
  noteCarActivity();
  isChargingNow = isCharging;
  currentChargerState = state;
}

void handleHVACStatus(bool isOn) {
  noteCarActivity();
  isHvacOn = isOn;
  
}

void handleCabinTemp(float temp) {
  noteCarActivity();
  cabinTemp = temp;
}

void handleHVACSetpoint(float setpoint) {
  noteCarActivity();
  // The car reports 0 for setpoint during remote climate. Ignore it if we already have a valid setpoint.
  if ((isHvacOn || activeSequence == CanSequence::HVAC_ON) && setpoint == 0.0f && currentSetpoint > 0.0f) {
      return;
  }
  currentSetpoint = setpoint;
}

void handleFanSpeed(float speed) {
  noteCarActivity();
  // The car reports 0 for fan speed during remote climate even though it is blowing.
  if ((isHvacOn || activeSequence == CanSequence::HVAC_ON) && speed == 0.0f && currentFanSpeed > 0.0f) {
      return;
  }
  currentFanSpeed = speed;
}

void handleHeatingMode(bool heating, bool cooling) {
  noteCarActivity();
  isHeatingEnabled = heating;
  isCoolingEnabled = cooling;
}

void handleVentilationMode(VentilationMode mode) {
  noteCarActivity();
  currentVentilationMode = mode;
}

void handleDoorStatus(bool fl, bool fr, bool rl, bool rr, bool trunk) {
  noteCarActivity();
  doorFL = fl;
  doorFR = fr;
  doorRL = rl;
  doorRR = rr;
  doorTrunk = trunk;
}

void handleLockStatus(bool locked) {
  noteCarActivity();
  // The 0x60D "locked" bit is an event, not a level: right after a real LOCK the
  // BCM drives it to 1, but on a bus that is just waking from sleep it reads 0
  // even though the doors are physically locked. OVMS stops repeating once the
  // requested state is seen for the same reason. So a "locked" edge is always
  // trusted, but an "unlocked" reading only counts when something independent
  // proves the car is genuinely awake and open: READY, an open door, or an
  // in-flight UNLOCK command. Otherwise keep the last known state instead of
  // showing "open" hours after the user locked the car with the door button.
  if (locked) {
    lockState = 1;
    return;
  }
  bool doorsOpen = doorFL || doorFR || doorRL || doorRR || doorTrunk;
  bool cmdUnlock = (activeSequence == CanSequence::UNLOCK_DOORS);
  bool carAwake = (evData.vehicleOn == 1);
  if (doorsOpen || cmdUnlock || carAwake) {
    lockState = 0;
  }
  // A sleeping/just-woken car reporting 0 with no other evidence: leave
  // lockState as-is (last trusted value or -1 unknown) rather than lying.
}

void handleHeadlightsStatus(bool on) {
  noteCarActivity();
  headlightsState = on;
}

void handleRawSOC(float soc) {
  noteCarActivity();
  currentSOC = soc;
}

void handleEvSOH(int sohPercent) {
  noteCarActivity();
  static unsigned long lastPub = 0;
  static int lastPubbed = -1;
  evData.soh = sohPercent;
  if (sohPercent == lastPubbed) return;
  if (lastPub != 0 && millis() - lastPub < 30000) return;
  lastPub = millis();
  lastPubbed = sohPercent;
}

void handleEvGids(int gids) {
  noteCarActivity();
  static int lastPubbed = -1;
  evData.gids = gids;
  if (gids == lastPubbed) return;
  if (gidsPubLastMs != 0 && millis() - gidsPubLastMs < 30000) {
    gidsPubPending = true;
    return;
  }
  gidsPubLastMs = millis();
  gidsPubPending = false;
  lastPubbed = gids;
}

void handleEvPackStatus(float voltage, float current) {
  noteCarActivity();
  static float lastPubbedV = -1.0f;
  static float lastPubbedA = 0.0f;
  evData.packVoltage = voltage;
  evData.packCurrent = current;
  evData.packPower = voltage * current / 1000.0f;
  evData.packDataValid = true;
  evData.packVoltageValid = true;
  const bool active = (evData.vehicleOn == 1) || (fabsf(current) > 1.0f);
  const unsigned long window = active ? 1000UL : 5000UL;
  if (packPubLastMs != 0 && millis() - packPubLastMs < window) {
    packPubPending = true;  // window full: publish the LATEST value when it opens
    return;
  }
  // While active the 1 s cadence is a heartbeat too: identical values are
  // still published, so the live view visibly ticks. Idle keeps the
  // change-only dedup to spare the broker.
  if (!active && voltage == lastPubbedV && current == lastPubbedA) return;
  packPubLastMs = millis();
  packPubPending = false;
  lastPubbedV = voltage;
  lastPubbedA = current;
  // force: while active the 1 s cadence is a heartbeat — identical values
  // are still published so the live view visibly ticks.
}

// Fires the deferred publishes scheduled by the throttled EV handlers above.
// Called from loop() so a value captured inside a throttle window is still
// sent (with the freshest cached reading) once the window expires.
void managePendingPublishes() {
  unsigned long now = millis();
  // Same dynamic window as handleEvPackStatus: 1 s while active, 5 s idle
  const unsigned long packWindow =
      (evData.vehicleOn == 1 || fabsf(evData.packCurrent) > 1.0f) ? 1000UL : 5000UL;
  if (packPubPending && evData.packDataValid &&
      now - packPubLastMs >= packWindow) {
    packPubPending = false;
    packPubLastMs = now;
    const bool activeNow =
        (evData.vehicleOn == 1 || fabsf(evData.packCurrent) > 1.0f);
  }
  if (gidsPubPending &&
      now - gidsPubLastMs >= 30000) {
    gidsPubPending = false;
    gidsPubLastMs = now;
  }
  if (ambientPubPending && evData.ambientTemp > -90 &&
      now - ambientPubLastMs >= 60000) {
    ambientPubPending = false;
    ambientPubLastMs = now;
  }
}

void handleOdometer(uint32_t km) {
  if (evData.odometerKm == km) return;
  evData.odometerKm = km;
}

void handleVin(const char* vin) {
  if (!vin || strlen(vin) != 17) return;
  strncpy(evData.vin, vin, sizeof(evData.vin) - 1);
  evData.vin[17] = '\0';
  Serial.printf("VIN: %s\n", evData.vin);
}

void handleEvAmbient(float ambientTemp) {
  noteCarActivity();
  static float lastPubbed = -99.0f;
  evData.ambientTemp = ambientTemp;
  if (ambientTemp == lastPubbed) return;
  if (ambientPubLastMs != 0 && millis() - ambientPubLastMs < 60000) {
    ambientPubPending = true;
    return;
  }
  ambientPubLastMs = millis();
  ambientPubPending = false;
  lastPubbed = ambientTemp;
}

void handleEvInstrumentSOC(float soc) {
  noteCarActivity();
  static unsigned long lastPub = 0;
  static float lastPubbed = -1.0f;
  evData.instrumentSOC = soc;
  if (soc == lastPubbed) return;
  if (lastPub != 0 && millis() - lastPub < 10000) return;
  lastPub = millis();
  lastPubbed = soc;
}

void handleEvBmsSOC(float soc) {
  noteCarActivity();
  if (soc <= 0.0f || soc > 100.0f) return;
  static unsigned long lastPub = 0;
  static float lastPubbed = -1.0f;
  currentSOC = soc;
  if (soc == lastPubbed) return;
  if (lastPub != 0 && millis() - lastPub < 10000) return;
  lastPub = millis();
  lastPubbed = soc;
}

void handleInstrumentRange(int km) {
  noteCarActivity();
  static unsigned long lastPub = 0;
  static int lastPubbed = -1;
  evData.instrumentRange = km;
  if (km == lastPubbed) return;
  if (lastPub != 0 && millis() - lastPub < 30000) return;
  lastPub = millis();
  lastPubbed = km;
}

void handleBatteryTemp(float temp) {
  noteCarActivity();
  static unsigned long lastPub = 0;
  static float lastPubbed = -99.0f;
  evData.batteryTemp = temp;
  if (temp == lastPubbed) return;
  if (lastPub != 0 && millis() - lastPub < 30000) return;
  lastPub = millis();
  lastPubbed = temp;
}

void handleEvVehicleOn(bool on) {
  // READY is genuine vehicle activity, not merely the scheduled wake burst.
  if (on) timerRefreshActive = false;
  noteCarActivity();
  int8_t v = on ? 1 : 0;
  if (evData.vehicleOn == v) return;
  evData.vehicleOn = v;
  // Track when the car has been continuously READY. A remote climate start can
  // make the BCM pulse READY briefly; only a lasting READY means the driver
  // took over and the remote session must be released (loop applies it).
  if (on) hvacReadyOnSinceMs = millis();
  else hvacReadyOnSinceMs = 0;
}

void logSequenceStart() {
  Serial.println("### Starting Sequence ###");
  Serial.println("# type(<,>,!) time(s) identifier data...");
}


// Busy helpers: a second command during an active sequence is rejected
// explicitly instead of being silently dropped.
static bool startSeqOrBusy(CanSequence seq) {
  if (startSequence(seq, millis(), "local_http")) {
    noteUserActivity();
    logSequenceStart();
    return true;
  }
  Serial.println("### Busy: command rejected, sequence still active ###");
  return false;
}
static void sendBusyHttp() {
  server.send(409, "text/plain", "Busy: previous command still running");
}

void handlePackVoltage(float voltage) {
  if (voltage < 200.0f || voltage > 500.0f) return;
  evData.packVoltage = voltage;
  evData.packVoltageValid = true;
}

void handleCellDelta(int millivolts) {
  if (millivolts < 0 || millivolts > 1000) return;
  evData.cellDeltaMv = millivolts;
}

void handleCellVoltages(const uint16_t* mv, uint8_t count) {
  if (!mv || count == 0 || count > 96) return;
  for (uint8_t i = 0; i < count; i++) evData.cellMv[i] = mv[i];
  evData.cellVoltagesValid = count == 96;
  // Aggregates: the weakest cell number is the diagnostic value (a single
  // lagging cell out of 96 points at degradation), the mean tracks capacity.
  uint16_t lo = mv[0], hi = mv[0];
  uint8_t loIdx = 0;
  uint32_t sum = 0;
  for (uint8_t i = 0; i < count; i++) {
    if (mv[i] < lo) { lo = mv[i]; loIdx = i; }
    if (mv[i] > hi) hi = mv[i];
    sum += mv[i];
  }
  evData.cellMvMin = lo;
  evData.cellMvMax = hi;
  evData.cellMvAvg = (int)(sum / count);
  evData.cellWeakNo = loIdx + 1;   // 1-based, matches LeafSpy cell numbering
  evData.cellReadMs = millis();
}

// 0x421 — селектор КПП. Пассивный широковещательный кадр, поэтому доверять
// можно только свежему значению: при заснувшей шине старый P не является
// событием (то же правило, что и для UDS-селектора).
static uint32_t selectorSeenMs = 0;

void handleSelectorPosition(int8_t gear) {
  if (gear < 1 || gear > 7) return;
  evData.selectorGear = gear;
  selectorSeenMs = millis();
}

// Age of the last 0x421 frame in ms; UINT32_MAX when never seen.
uint32_t selectorAgeMs() {
  return selectorSeenMs ? (uint32_t)(millis() - selectorSeenMs) : UINT32_MAX;
}

void handleTpmsPressures(const float* psi, uint8_t validBits) {
  if (!psi) return;
  for (int i = 0; i < 4; i++) {
    float v = psi[i];
    // 0 means "no sensor / no data" on cars without TPMS; a real pressure is
    // always above 10 psi.
    if (v > 10.0f && v < 150.0f) {
      evData.tpmsPsi[i] = v;
      evData.tpmsSeen |= (uint8_t)(1 << i);
    }
  }
  (void)validBits;
}
static void sendCommandNotEnabledHttp() {
  server.send(501, "application/json", "{\"error\":\"command_not_enabled\"}");
}

// Update data (Wake up)
void handleRefresh() {
  Serial.println("### Refresh! ###");
  if (!startSeqOrBusy(CanSequence::REFRESH)) { sendBusyHttp(); return; }
  // No EV-CAN timing sweep here. It used to be started whenever canFramesA was
  // 0, i.e. exactly when the car was asleep — and then a "refresh" turned into
  // a multi-second MCP2515 clock/bitrate sweep that re-tuned the controller
  // while the page was waiting. The sweep still runs on its own schedule in
  // manageEvCAN(); pressing refresh must only wake the car.
  server.sendHeader("Location", "/");
  server.send(303);
}

// Called from the history logger when EV-CAN shows charge current but the
// gateway has not reported the charge yet. Read-only wake sequence.
void requestVehicleWake() {
  if (otaInProgress) return;
  if (activeSequence == CanSequence::NONE) {
    startSequence(CanSequence::REFRESH, millis(), "trip_log");
  }
}


void handleHvacOn() {
  Serial.println("### HVAC ON! ###");
  float setpoint = 0.0f;
  if (server.hasArg("setpoint")) {
    setpoint = server.arg("setpoint").toFloat();
    if (setpoint < 16.0f || setpoint > 32.0f) {
      server.send(400, "text/plain", "Invalid HVAC setpoint");
      return;
    }
  }
  uint16_t minutes = server.hasArg("minutes") ? (uint16_t)server.arg("minutes").toInt() : 0;
  if (!validHvacMinutes(minutes)) { server.send(400, "text/plain", "Invalid HVAC duration"); return; }
  Serial.print("Setpoint: ");
  Serial.println(setpoint);
  if (!startSeqOrBusy(CanSequence::HVAC_ON)) { sendBusyHttp(); return; }
  hvacOnFrameBegin();
  // minutes == 0 used to mean "no limit": the blower then ran until someone
  // switched it off. Arm a bounded session and remember the choice so the
  // call-triggered climate uses the same duration.
  armHvacTimer(minutes);
  if (minutes > 0) setClimateMinutes(minutes);
  setHVACTargetTemperature(setpoint);
  if (setpoint > 0.0f) {
  }
  server.sendHeader("Location", "/"); 
  server.send(303);
}


void handleHvacOff() {
  Serial.println("### HVAC OFF! ###");
  if (!startSeqOrBusy(CanSequence::HVAC_OFF)) { sendBusyHttp(); return; }
  cancelHvacTimer();
  server.sendHeader("Location", "/"); 
  server.send(303);
}




void handleChargeOn() {
  Serial.println("### Charge ON! ###");
  if (!startSeqOrBusy(CanSequence::CHARGE_ON)) { sendBusyHttp(); return; }
  server.sendHeader("Location", "/"); 
  server.send(303);
}

void handleUnlock() {
  if (!getLockingEnabled()) {
    Serial.println("### Unlock Doors: Feature disabled ###");
    server.send(403, "text/plain", "Door locking is disabled. Enable it via CLI: set locking_enabled true");
    return;
  }
  Serial.println("### Unlock Doors! ###");
  if (!startSeqOrBusy(CanSequence::UNLOCK_DOORS)) { sendBusyHttp(); return; }
  server.sendHeader("Location", "/"); server.send(303);
}

void handleLock() {
  if (!getLockingEnabled()) {
    Serial.println("### Lock Doors: Feature disabled ###");
    server.send(403, "text/plain", "Door locking is disabled. Enable it via CLI: set locking_enabled true");
    return;
  }
  Serial.println("### Lock Doors! ###");
  if (!startSeqOrBusy(CanSequence::LOCK_DOORS)) { sendBusyHttp(); return; }
  server.sendHeader("Location", "/"); server.send(303);
}


void handleChargeOff() {
  Serial.println("### Charge OFF! ###");
  // must see the car's LBC frames for the replacement to be built, which is
  // the case while charging. Without EV-CAN the command cannot work at all -
  // say so instead of a misleading "accepted".
  if (!evCanIsUp()) {
    server.send(503, "application/json",
                "{\"ok\":false,\"error\":\"ev_can_not_ready\"}");
    return;
  }
  evCanArmChargeStop();
  server.sendHeader("Location", "/");
  server.send(303);
}


void handleLights() {
  Serial.println("### Lights flash! ###");
  if (!startSeqOrBusy(CanSequence::LIGHTS)) { sendBusyHttp(); return; }
  server.sendHeader("Location", "/");
  server.send(303);
}


void handleHornLights() {
  Serial.println("### Horn + Lights! ###");
  sendCommandNotEnabledHttp();
}


void handleRhlOff() {
  Serial.println("### Lights/signal OFF! ###");
  sendCommandNotEnabledHttp();
}


// The saved-network list (up to WIFI_NET_MAX entries) lives in wifiNets.*.
// "Profile" below just means an index into that list, kept as the name the
// reconnect logic already uses.
static const char* wifiProfileSsid(uint8_t index) {
  return wifiNetsSsid(index);
}

static const char* wifiProfilePassword(uint8_t index) {
  return wifiNetsPass(index);
}

static bool wifiStaEnabled() {
  return wifiNetsCount() > 0;
}

static void connectWifiProfile(bool rotateProfile = false) {
  int bestProfile = -1;
  int bestRssi = -1000;
  uint8_t total = wifiNetsCount();
  if (total == 0) return;
  if (rotateProfile) {
    for (uint8_t step = 1; step <= total; step++) {
      uint8_t candidate = (uint8_t)((currentWifiProfile + step) % total);
      if (wifiProfileSsid(candidate)[0]) { bestProfile = candidate; break; }
    }
  } else if (currentWifiProfile < total && wifiProfileSsid(currentWifiProfile)[0]) {
    // Остаёмся на текущем профиле: смена профиля на каждой попытке гоняет плату
    // по сети, которую здесь не видно.
    bestProfile = currentWifiProfile;
  } else {
    // Do not block boot on a scan: a hidden/weak AP may be missed, while a
    // direct association can still succeed. Try the preferred saved profile
    // first; the reconnect path rotates through the remaining profiles.
    for (uint8_t profile = 0; profile < total; profile++) {
      if (wifiProfileSsid(profile)[0]) { bestProfile = profile; break; }
    }
  }
  if (bestProfile < 0) return;
  // Do not restart an association that is already running. Arduino reports the
  // driver's "connecting" state as WL_IDLE_STATUS *or* WL_DISCONNECTED, so the
  // old code tore the attempt down and called begin() again; the driver
  // answered "sta is connecting, cannot set config" and the attempt was wasted.
  // That is why a board could spend minutes hopping profiles before it joined.
  wl_status_t st = (wl_status_t)WiFi.status();
  if (st == WL_CONNECTED && WiFi.SSID() == String(wifiProfileSsid(bestProfile))) return;
  if (wifiBeginMs != 0 && millis() - wifiBeginMs < 20000UL) {
    return;   // still associating: let it finish
  }
  currentWifiProfile = (uint8_t)bestProfile;
  Serial.printf("Wi-Fi: connecting profile %u SSID=%s RSSI=%d\n",
                currentWifiProfile + 1, wifiProfileSsid(currentWifiProfile), bestRssi);
  // A weak 5 V rail sags on Wi-Fi peaks (brownout reboot looks like a page
  // reload). 11 dBm is still plenty for a car parked near the house.
  WiFi.setTxPower(WIFI_POWER_11dBm);
  // Quiesce the driver before re-configuring it, whatever it claims: only a
  // real disconnect clears the in-flight state that blocks begin().
  wifiSelfDisconnect = true;
  wifiSelfDisconnectMs = millis();
  WiFi.disconnect(false, false);
  delay(250);
  wifiBeginMs = millis();
  wifiSawNoAp = false;
  const char* ssid = wifiProfileSsid(currentWifiProfile);
  const char* pass = wifiProfilePassword(currentWifiProfile);
  for (uint8_t attempt = 0; attempt < 4; attempt++) {
    if (WiFi.begin(ssid, pass)) return;
    delay(400);
  }
  Serial.println("Wi-Fi: begin() refused four times");
}

// Принудительное переподключение Wi-Fi из консоли: без перезагрузки платы.
// Заодно проверка восстановления, когда сеть «моргнула».
void wifiForceReconnect() {
  Serial.println("Wi-Fi: forced re-association");
  wifiKicks++;
  wifiBeginMs = 0;   // a forced reconnect must not be blocked by the guard
  wifiSelfDisconnect = true;
  wifiSelfDisconnectMs = millis();
  WiFi.disconnect(false, false);
  delay(400);
  connectWifiProfile();
}

// Apply saved network settings to the running radio. Everything here used to
// require a reboot, which cost 30+ s of an unreachable board, made "leave the
// settings page" look like a crash and - because the reboot also dropped the
// AP - forced the user to reconnect the phone to the old access point name.
void applyNetworkSettingsNow() {
  // 1. Own access point: re-create it so a new name/password takes effect.
  if (strlen(getApSSID()) > 0) {
    if ((WiFi.getMode() & WIFI_AP) == 0) {
      WiFi.mode((wifi_mode_t)(WiFi.getMode() | WIFI_AP));
    }
    startSoftAp();
  } else if ((WiFi.getMode() & WIFI_AP) != 0) {
    WiFi.softAPdisconnect(true);
    apChannelInUse = 0;
    Serial.println("WiFi: access point disabled");
  }

  // 2. Board name: only re-bind the responders when the name actually changed.
  // MDNS.end()+begin() is the fragile rebind that used to leave the board
  // without a name until the next reboot, and every saved-network edit used to
  // go through it - that is how leaf.local died again after the .231 fix.
  char wantHost[64];
  mdnsSafeHost(wantHost, sizeof(wantHost));
  if (strcmp(wantHost, mdnsNameLive) != 0) {
    if (mdnsUp) stopMdnsServices();
    startMdnsServices();
  }

  // 3. Saved networks: only re-associate when the profile actually in use
  // changed. Editing an unused slot must not drop a live connection.
  if (!wifiStaEnabled()) {
    if (WiFi.status() == WL_CONNECTED) {
      wifiSelfDisconnect = true;
      wifiSelfDisconnectMs = millis();
      WiFi.disconnect(false, false);
      Serial.println("WiFi: no saved network left, association stopped");
    }
  } else {
    const char* want = wifiProfileSsid(currentWifiProfile);
    bool changed = (strlen(want) == 0) || (WiFi.SSID() != String(want));
    if (changed || WiFi.status() != WL_CONNECTED) {
      Serial.println("WiFi: profile changed, re-associating without a reboot");
      wifiBeginMs = 0;   // a settings change must take effect immediately
      connectWifiProfile();
    }
  }

  // 4. The AP must sit on the same channel as the STA.
  reconcileApChannel();
}

void manageWiFi() {
  if(!wifiEnabled) return;
  bool staEnabled = wifiStaEnabled();
  static bool wifiAvailable = false;
  // Сколько раз подряд не удалось подняться на текущем профиле. Профиль меняем
  // только после трёх неудач: иначе плата скачет между рабочей сетью и
  // сохранённым, но отсутствующим профилем и мигает в сети (NO_AP_FOUND).
  static uint8_t profileFails = 0;

  // mDNS is kept alive across link changes, but a single failed (re)bind must
  // not leave the board nameless until the next reboot: retry every 10 s while
  // the responder is down. This is what makes leaf.local recover on its own.
  if (!mdnsUp && millis() - mdnsRetryMs > 10000UL) startMdnsServices();

  if (!staEnabled) {
    // AP-only mode, no STA connection to manage
    if (!wifiAvailable) {
      Serial.println("\nAP-only mode active!");
      startMdnsServices();

      Serial.print("You can find the UI in the browser at: http://");
      Serial.print(getHostName());
      Serial.print(".local or http://");
      Serial.print(getHostName());
      Serial.println(" or by AP IP address (usually 192.168.4.1):");
      Serial.println(WiFi.softAPIP());
      wifiAvailable = true;
    }
    return;
  }

  // setup() has already started the first association. Do not immediately
  // disconnect it on the first loop iteration just because the timer was 0.
  static unsigned long previousAttemptTime = millis();
  static unsigned long staDownSinceMs = 0;
  static uint8_t retryStep = 0;
  // Let a slow WPA/DHCP association finish before disconnecting to try the
  // next profile. Short retries repeatedly tore down a working attempt.
  static const unsigned long retryBackoffMs[] = {20000, 30000, 45000, 60000};
  static const unsigned long apClientRetryMs = 60000;
  unsigned long currentTime = millis();

  if (WiFi.status() != WL_CONNECTED)
  {
    if (staDownSinceMs == 0) staDownSinceMs = currentTime;
    wifiStaDownSinceMs = staDownSinceMs;
    if (wifiAvailable) {
      // With the AP still up, leaf.local must keep working from the phone that
      // is connected to it: do not tear mDNS down only because the STA link
      // dropped.
      if ((WiFi.getMode() & WIFI_AP) == 0) {
        Serial.println("WiFi disconnected, stopping mDNS/NBNS services...");
        stopMdnsServices();
      }
      wifiAvailable = false;
    }

    // Retrying every 5 s called WiFi.disconnect()+WiFi.begin() again while the
    // previous association was still in progress. At -90 dBm an association
    // needs longer than that, so the STA never finished and the board looked
    // alive (AP beaconing, visible from a phone) while being unreachable on
    // the network. Back off instead, and restart the radio if it stays dead.
    unsigned long interval = retryBackoffMs[retryStep > 3 ? 3 : retryStep];
    // Polling the settings page over the AP must not freeze STA recovery or
    // reset the reported outage age. Space attempts out to protect AP clients.
    bool apClientActive = WiFi.softAPgetStationNum() > 0 &&
                          lastUserActivityMs != 0 &&
                          currentTime - lastUserActivityMs < 300000UL;
    // After 45 s without a link, raise a recovery AP. This is the only
    // way back in when the saved password is wrong (e.g. autocapitalised on a
    // phone keyboard) and the board is not on the house network. Two minutes
    // used to feel broken: the user power-cycled the board and still waited
    // with no AP in sight. The hint flag also makes the next boot start the
    // AP immediately instead of re-waiting.
    if (currentTime - staDownSinceMs > 45000UL && (WiFi.getMode() & WIFI_AP) == 0) {
      Serial.println("WiFi: starting recovery AP");
      setWifiRecoveryHint(true);
      WiFi.mode(WIFI_AP_STA);
      WiFi.setSleep(false);
      startSoftAp();
      syncCaptiveDns();
      startMdnsServices();
    }
    if (currentTime - previousAttemptTime >= (apClientActive ? apClientRetryMs : interval)) {
      if (!apClientActive && currentTime - staDownSinceMs >= 300000UL) {
        // Radio restarts did not bring the link back three times in a row:
        // this is a stuck driver state, not weak signal. A full reboot is the
        // only reliable way out, and it is much better than sitting offline
        // until someone power-cycles the car.
        if (++wifiRadioRestarts >= 6) {
          Serial.println("WiFi: 6 radio restarts without a link, rebooting");
          recordSoftwareRestart(4);
          delay(200);
          ESP.restart();
        }
        Serial.println("WiFi: STA down for 5 min, restarting the radio");
        // The UDP pcb must not outlive the interface it is bound to.
        if (apDnsActive) apDnsStop();
        if (mdnsUp) stopMdnsServices();
        captivePortalActive = false;
        wifiSelfDisconnect = true;
        wifiSelfDisconnectMs = millis();
        WiFi.disconnect(true, false);
        WiFi.mode(WIFI_OFF);
        delay(300);
        WiFi.mode(strlen(getApSSID()) > 0 ? WIFI_AP_STA : WIFI_STA);
        WiFi.setSleep(false);
        // The radio restart dropped the AP configuration, so startSoftAp()
        // re-creates it; the channel is unknown again until the STA links up.
        apChannelInUse = 0;
        startSoftAp();
        syncCaptiveDns();
        staDownSinceMs = currentTime;
        wifiStaDownSinceMs = staDownSinceMs;
        retryStep = 0;
      }
      Serial.printf("WiFi connection missing, status=%d; trying profile %u...\n",
                    (int)WiFi.status(), (unsigned)(currentWifiProfile + 1));
      // A network that is not even visible cannot be "worth retrying": reason
      // 201 is NO_AP_FOUND. Waiting for three failures on it kept the board
      // offline for ~95 s before it tried the saved network that does exist.
      // Auth/association failures still get the three tries.
      bool rotate = profileFails >= 3 || wifiSawNoAp;
      connectWifiProfile(rotate);
      profileFails = rotate ? 0 : (uint8_t)(profileFails + 1);
      previousAttemptTime = currentTime;
      if (retryStep < 3) retryStep++;
    }
  }
  else if (!wifiAvailable) {
    staDownSinceMs = 0;
    wifiStaDownSinceMs = 0;
    retryStep = 0;
    previousAttemptTime = currentTime;
    Serial.println("\nWi-Fi connected!");
    wifiRadioRestarts = 0;
    profileFails = 0;
    // The saved network is reachable again — the next reboot must not raise
    // the setup AP on the stale recovery hint.
    if (getWifiRecoveryHint()) setWifiRecoveryHint(false);
    if (!timeSyncStarted) {
      // No RTC on the board. NTP gives the real UTC epoch and the +3 h offset
      // makes localtime_r() (used for the night tariff) Moscow time.
      configTime(getTzOffset(), 0, "pool.ntp.org", "time.cloudflare.com");
      timeSyncStarted = true;
      Serial.println("NTP: time sync started");
    }

    // Rebind only when the responder has no address or the address changed.
    // A working responder must not be torn down on every association: each
    // end+begin is a chance for mdns_init() to fail with the sockets still
    // held, which is exactly how leaf.local "worked, then stopped working"
    // over the course of a day.
    if (!mdnsUp || (uint32_t)WiFi.localIP() != mdnsStaIp) {
      if (mdnsUp) stopMdnsServices();
      startMdnsServices();
    }
    // The AP is up on channel 1 from before the association. Put it on the
    // house channel now, otherwise the single radio hops and mDNS multicast
    // (leaf.local from a phone) never reaches the board.
    reconcileApChannel();
    syncCaptiveDns();

    Serial.print("You can find the UI in the browser at: http://");
    Serial.print(getHostName());
    Serial.print(".local or http://");
    Serial.print(getHostName());
    Serial.println(" or by IP address:");
    Serial.println(WiFi.localIP());
    wifiAvailable = true;
  }

  // --- сторож «тихого» зависания Wi-Fi --------------------------------------
  // Драйвер умеет залипнуть в состоянии WL_CONNECTED без данных, и тогда обычная
  // ветка восстановления выше молчит. Раньше сторож смотрел на возраст ответа
  // СЕРВЕРА и потому рвал исправный Wi-Fi каждый раз, когда сервер перезапускали
  // или он просто тормозил: плата отваливалась от домашней сети из-за чужой
  // проблемы. Теперь поводом может быть только сеть: сначала проверяем, отвечает
  // ли шлюз, и лишь если молчит и он — перезапускаем радио.
  if (WiFi.status() == WL_CONNECTED) {
    lastWifiRssiDbm = WiFi.RSSI();
    static unsigned long lastKickMs = 0;
    static uint8_t deadSteps = 0;
    unsigned long idle = serverWifiIdleMs();
    if (idle > 180000UL && currentTime - lastKickMs > 60000UL) {
      lastKickMs = currentTime;
      bool gwOk = true;
      if (currentTime - wifiLastGatewayProbeMs > 5000UL) {
        wifiLastGatewayProbeMs = currentTime;
        IPAddress gw = WiFi.gatewayIP();
        gwOk = false;
        if ((uint32_t)gw != 0) {
          WiFiClient probe;
          // DNS (53) or the router's web UI (80) is almost always open; if
          // neither accepts a connection the LAN path itself is gone.
          if (probe.connect(gw, 53, 700) || probe.connect(gw, 80, 700)) gwOk = true;
          probe.stop();
        }
        if (!gwOk) wifiGatewayFails++;
      }
      if (gwOk) {
        // The network is fine; the server is not our business here. Reset the
        // counter so a later real stall starts from a clean slate.
        deadSteps = 0;
      } else if (++deadSteps > 2) {
        Serial.println("WiFi: gateway silent for 3 checks, restarting the radio");
        wifiKicks++;
        wifiSelfDisconnect = true;
        wifiSelfDisconnectMs = millis();
        WiFi.disconnect(true, false);
        delay(300);
        WiFi.mode(strlen(getApSSID()) > 0 ? WIFI_AP_STA : WIFI_STA);
        WiFi.setSleep(false);
        if ((WiFi.getMode() & WIFI_AP) != 0) startSoftAp();
        connectWifiProfile();
        deadSteps = 0;
      } else if (deadSteps == 1) {
        Serial.printf("WiFi: gateway does not answer (server idle %lu s), re-associating\n",
                      idle / 1000UL);
        wifiKicks++;
        wifiForceReconnect();
      }
    } else if (idle < 30000UL) {
      deadSteps = 0;
    }
  }
}

void wifiEvent(WiFiEvent_t event, WiFiEventInfo_t info) {
  if (event == ARDUINO_EVENT_WIFI_STA_CONNECTED) {
    wifiConnectedSinceMs = millis();
    wifiBeginMs = 0;
    return;
  }
  if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
    lastWifiDisconnectReason = (int)info.wifi_sta_disconnected.reason;
    if (lastWifiDisconnectReason == 201) wifiSawNoAp = true;
    Serial.printf("  STA disconnected, reason=%d, last RSSI=%d dBm\n",
                  (int)info.wifi_sta_disconnected.reason, (int)lastWifiRssiDbm);
    // Our own teardown must not be booked as a fault. The flag is only trusted
    // for a few seconds, otherwise a lost event would swallow a real drop.
    bool self = wifiSelfDisconnect && millis() - wifiSelfDisconnectMs < 5000UL;
    wifiSelfDisconnect = false;
    // A link that never held for half a minute is a failed attempt, not a loss:
    // counting those inflated the number to tens of thousands.
    bool held = wifiConnectedSinceMs != 0 && millis() - wifiConnectedSinceMs > 30000UL;
    wifiConnectedSinceMs = 0;
    if (self || !held) return;
    // Учитываем каждый отвал и пишем в NVS не чаще раза в 10 с: обработчик
    // зовётся из задачи Wi-Fi, лишние записи во флеш там ни к чему.
    wifiDropReason = lastWifiDisconnectReason;
    wifiDropCount++;
    wifiDropUpS = millis() / 1000UL;
    wifiDropHeap = ESP.getFreeHeap();
    if (wifiStatsSavedMs == 0 || millis() - wifiStatsSavedMs > 10000UL) {
      wifiStatsSavedMs = millis();
      saveWifiStats();
    }
  }
}

// --- Команды с сервера LeafControl ---------------------------------------
// Сервер присылает имя команды Рё аргументы; исполняем те же последовательности,
// что Рё локальные кнопки веб-интерфейса.
static void handleServerCommand(const char* name, const char* argsJson) {
  if (!strcmp(name, "history_clear")) {
    // Сервер — источник правды: очистка истории приходит сюда even if the
    // board was offline when the user cleared it.
    // Без явного scope команда не выполняется: раньше пустой argsJson
    // означал "all" и стирал поездки, зарядки и климат разом.
    char scope[16] = "";
    const char* p = strstr(argsJson, "\"scope\"");
    if (p) {
      const char* q = strchr(p, ':');
      if (q) {
        if (strstr(q, "\"trips\"")) snprintf(scope, sizeof(scope), "trips");
        else if (strstr(q, "\"charges\"")) snprintf(scope, sizeof(scope), "charges");
        else if (strstr(q, "\"all\"")) snprintf(scope, sizeof(scope), "all");
      }
    }
    if (!scope[0]) {
      Serial.println("[srv] history_clear без scope проигнорирована");
    } else {
      tripLogClearKind(scope);
      Serial.printf("[srv] history cleared by server: %s\n", scope);
    }
  } else if (!strcmp(name, "clim_on")) {
    const char* p = strstr(argsJson, "\"minutes\":");
    int minutes = p ? atoi(p + 10) : 0;
    if (minutes < 1 || minutes > 60) minutes = hvacMinutesOrDefault(0);
    // Start the CAN command first: arming a deadline for a rejected (busy)
    // request would queue a pointless HVAC_OFF minutes later.
    if (startSequence(CanSequence::HVAC_ON, millis(), "server")) {
      hvacOnFrameBegin();
      armHvacTimer((uint16_t)minutes);
      setClimateMinutes(minutes);
      Serial.printf("[srv] климат ON на %d мин\n", minutes);
    } else {
      Serial.println("[srv] climate command rejected: CAN sequence busy");
    }
  } else if (!strcmp(name, "clim_off")) {
    cancelHvacTimer();
    startSequence(CanSequence::HVAC_OFF, millis(), "server");
  } else if (!strcmp(name, "lock")) {
    startSequence(CanSequence::LOCK_DOORS, millis(), "server");
  } else if (!strcmp(name, "unlock")) {
    startSequence(CanSequence::UNLOCK_DOORS, millis(), "server");
  } else if (!strcmp(name, "lights")) {
    startSequence(CanSequence::LIGHTS, millis(), "server");
  } else if (!strcmp(name, "horn")) {
    startSequence(CanSequence::HORN_LIGHTS, millis(), "server");
  } else if (!strcmp(name, "refresh")) {
    startSequence(CanSequence::REFRESH, millis(), "server");
  } else if (!strcmp(name, "test_avn")) {
    sendAvnButtonPair();  // manual probe only, never automatic
  } else if (!strcmp(name, "charge_start")) {
    startSequence(CanSequence::CHARGE_ON, millis(), "server");
  } else if (!strcmp(name, "charge_stop")) {
    startSequence(CanSequence::CHARGE_OFF, millis(), "server");
  } else {
    Serial.printf("[srv] неизвестная команда: %s\n", name);
  }
}

void setup() {
  Serial.begin(115200);
  // The phase recorded before the last reset says where a panic happened.
  crashPhaseAtBoot = crashPhase;
  crashPhase = 0;
  // Keep the reset reason of the *previous* boot in NVS: after a reboot the
  // live reason only describes this boot, so "the board disappeared for 10 s"
  // could not be told apart from "Wi-Fi dropped" without it.
  {
    Preferences p;
    if (p.begin("leafboot", false)) {
      uint8_t prev = p.getUChar("prevrst", 0xFF);
      p.putUChar("prevrst", (uint8_t)esp_reset_reason());
      p.end();
      prevResetReason = prev;
    }
  }
  loadSoftwareRestart();
#if defined(LEAF_BOARD_TCALL) && (LEAF_BOARD_TCALL) && (BOARD_HAS_MODEM == 0)
  // CAN is wired to the SIM800 UART pins in this profile; keep the modem off.
  pinMode(BOARD_MODEM_POWER_ON, OUTPUT);
  digitalWrite(BOARD_MODEM_POWER_ON, LOW);
  pinMode(BOARD_MODEM_PWRKEY, OUTPUT);
  digitalWrite(BOARD_MODEM_PWRKEY, HIGH);
#endif
  // Arduino loopTask runs on core 1. Keep recovery on core 0 so a blocking
  // HTTP/network call cannot also starve the task responsible for rebooting.
  BaseType_t supervisorResult = xTaskCreatePinnedToCore(
      loopSupervisorTask, "loop-watch", 3072, nullptr, 1, nullptr, 0);
  if (supervisorResult != pdPASS) {
    Serial.println("### ERROR: failed to start cross-core loop supervisor ###");
  }
  Serial.printf("### Leaf Control %s: %s ###\n", LEAF_FIRMWARE_VERSION, LEAF_FIRMWARE_DESCRIPTION);
  Serial.printf("### Board: %s, PSRAM: %u bytes, flash: %u bytes ###\n",
                BOARD_NAME, (unsigned)ESP.getPsramSize(), (unsigned)ESP.getFlashChipSize());
  WiFi.onEvent(wifiEvent);
  initConfiguration();
  wifiNetsInit();
  loadWifiStats();
  clockRestore();
  simTrafficInit();
  modemInit();

  // РРјСЏ РїР»Р°С‚С‹ РІ СЃРµС‚Рё (DHCP hostname). Р‘РµР· СЌС‚РѕРіРѕ С‚РµР»РµС„РѕРЅ/СЂРѕСѓС‚РµСЂ РїРѕРєР°Р·С‹РІР°РµС‚
  // её как esp32-xxxxxx. Берём host_name из настроек, по умолчанию «leaf».
  {
    String host = getHostName();
    host.trim();
    if (host.isEmpty()) host = "leaf";
    WiFi.setHostname(host.c_str());
    WiFi.softAPsetHostname(host.c_str());
    Serial.printf("[wifi] hostname: %s\n", host.c_str());
  }

  wokeFromTimer = (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_TIMER);
  if (wokeFromTimer) {
    Serial.printf("### Woke from deep sleep (idle %llu s) ###\n",
                  (unsigned long long)rtcState.idleSec);
    restoreFromRtc();
  }

  bool staEnabled = wifiStaEnabled();
  bool apEnabled = strlen(getApSSID()) > 0;

  if (apEnabled) {
      size_t apPassLen = strlen(getApPassword());
      if (apPassLen > 0 && apPassLen < 8) {
          Serial.println("Error: AP password is too short (must be >= 8 chars). AP mode will be disabled.");
          apEnabled = false;
      }
  }
  
  if (staEnabled && apEnabled) {
      WiFi.mode(WIFI_AP_STA);
      WiFi.setSleep(false);
      // Channel 1 used to be hard-coded here. The house network is usually
      // elsewhere, and one radio cannot serve two channels: mDNS multicast
      // (leaf.local) died while unicast kept working. ReconcileApChannel()
      // moves the AP as soon as the STA channel is known.
      uint8_t apCh = staChannelOr1();
      bool apOk;
      if (strlen(getApPassword()) > 0) {
          apOk = WiFi.softAP(getApSSID(), getApPassword(), apCh, false, 4);
      } else {
          apOk = WiFi.softAP(getApSSID(), "", apCh, false, 4);
      }
      // Recorded as live so the first settings save does not tear down an AP
      // that boot has just created with the same parameters.
      if (apOk) noteApLive(getApSSID(), getApPassword(), apCh);
      else apChannelInUse = 0;
      Serial.printf("softAP(%s)=%s ch=%u ip=%s mode=%d\n", getApSSID(),
                    apOk ? "OK" : "FAIL", (unsigned)apCh,
                    WiFi.softAPIP().toString().c_str(), (int)WiFi.getMode());
      Serial.printf("AP status=%d SSID=%s IP=%s\n", (int)WiFi.softAPgetStationNum(),
                    getApSSID(), WiFi.softAPIP().toString().c_str());
      WiFi.setAutoReconnect(false);  // manageWiFi() owns re-association; the driver retried the wrong SSID forever and blocked begin()
      connectWifiProfile();
      WiFi.setSleep(false);
      wifiEnabled = true;
  } else if (staEnabled) {
      if (getWifiRecoveryHint()) {
        // The previous session ended with the saved network unreachable
        // (recovery AP). Raise the setup AP right at boot: making the user
        // wait through the 45 s timeout after every power cycle felt broken.
        Serial.println("WiFi: recovery hint - starting setup AP at boot");
        WiFi.mode(WIFI_AP_STA);
        WiFi.setSleep(false);
        WiFi.softAP("LeafControl-Setup");
        WiFi.setAutoReconnect(false);  // manageWiFi() owns re-association; the driver retried the wrong SSID forever and blocked begin()
        connectWifiProfile();
        WiFi.setSleep(false);
      } else {
        WiFi.mode(WIFI_STA);
        WiFi.setAutoReconnect(false);  // manageWiFi() owns re-association; the driver retried the wrong SSID forever and blocked begin()
        connectWifiProfile();
        WiFi.setSleep(false);
      }
      wifiEnabled = true;
  } else if (apEnabled) {
      WiFi.mode(WIFI_AP_STA);
      int n = WiFi.scanNetworks();
      Serial.printf("scanNetworks=%d\n", n);
      for (int i = 0; i < n && i < 20; i++) {
          Serial.printf("  seen: %s ch=%d rssi=%d\n", WiFi.SSID(i).c_str(), WiFi.channel(i), WiFi.RSSI(i));
      }
      WiFi.scanDelete();
      WiFi.mode(WIFI_AP);
      bool apOk;
      if (strlen(getApPassword()) > 0) {
          apOk = WiFi.softAP(getApSSID(), getApPassword());
      } else {
          apOk = WiFi.softAP(getApSSID());
      }
      Serial.printf("softAP(%s)=%s mode=%d status=%d\n", getApSSID(),
                    apOk ? "OK" : "FAIL", (int)WiFi.getMode(), (int)WiFi.status());
      WiFi.scanDelete();
      WiFi.setSleep(false);
      wifiEnabled = true;
  }
  else {
    // Never run with the radio fully off: with both SSIDs empty the settings
    // page would be unreachable (serial CLI only). Fall back to a config AP.
    Serial.println("WiFi disabled — starting fallback AP \"LeafControl-Setup\"");
    WiFi.mode(WIFI_AP);
    WiFi.softAP("LeafControl-Setup");
    WiFi.setSleep(false);
    wifiEnabled = true;
  }

  // Hold every MCP2515 CS line HIGH before the first SPI transaction.
  // setupEvCAN() runs first and the other modules' CS pins are still floating
  // inputs at that point: a floating CS lets a not-yet-initialised controller
  // drive the shared MISO and corrupt the active chip's reads (EV-CAN passed
  // or failed randomly between boots for exactly this reason).
#if defined(BOARD_CAR_CAN_MCP2515) && BOARD_CAR_CAN_MCP2515
  pinMode(BOARD_CAR_MCP_CS, OUTPUT);     digitalWrite(BOARD_CAR_MCP_CS, HIGH);
  pinMode(BOARD_EVCAN_SPI_CS, OUTPUT);   digitalWrite(BOARD_EVCAN_SPI_CS, HIGH);
  pinMode(BOARD_AUXCAN_SPI_CS, OUTPUT);  digitalWrite(BOARD_AUXCAN_SPI_CS, HIGH);
#endif
  // EV-CAN first: its MISO probe briefly reconfigures GPIO35, so the CAR-CAN
  // driver must be installed afterwards.
  setupEvCAN();
  setupCAN();
  tripLogInit();

  // leaf.local must also work when the phone is attached to the board's own
  // access point, which is the first-run case and the usual recovery path.
  if (wifiEnabled && (WiFi.getMode() & WIFI_AP) != 0) startMdnsServices();

  if (wokeFromTimer) {
    timerRefreshActive = true;
    if (startSequence(CanSequence::REFRESH, millis(), "timer_wake")) {
      Serial.println("### Timer wake: automatic vehicle refresh started ###");
      logSequenceStart();
    } else {
      timerRefreshActive = false;
      Serial.println("### Timer wake: automatic vehicle refresh failed to start ###");
    }
  }

  if (wifiEnabled) {
      const char* trackedHeaders[] = {"Cookie"};
      server.collectHeaders(trackedHeaders, 1);
      // collectHeaders() narrows the set to the listed keys, which silently
      // dropped Accept-Encoding and disabled the gzip path. Ask for everything:
      // this core has no per-request cost worth worrying about here.
      server.collectAllHeaders();
      // Сторож цикла: 5 с тик, перезагрузка после 90 с без прогресса.
  xTaskCreatePinnedToCore(loopWatchdogTask, "loop-wd", 3072, nullptr, 1, nullptr, 0);

  server.on("/", handleRootEntry);
#if !LEAF_PROFILE_NET
      server.on("/app", handleRoot);
      server.on("/ui", HTTP_POST, handleUiSwitch);
      server.on("/lite", handleLite);
      server.on("/lite.html", handleLite);
server.on("/leaf.webp", handleLeafImg);
server.on("/leaf.png", handleLeafImg);
// status-picture overlays (only the ones present in the build are served)
for (size_t i = 0; i < WEBAPP_ASSET_COUNT; i++) {
  server.on(WEBAPP_ASSETS[i].path, HTTP_GET, handleWebAppImage);
}
#endif
      server.on("/api/status", handleApiStatus);
      server.on("/api/config", HTTP_GET, handleApiConfigGet);
      server.on("/api/config", HTTP_POST, handleApiConfigSave);
      server.on("/api/time", HTTP_POST, handleApiTime);
      server.on("/api/time", HTTP_GET, handleApiTime);
      server.on("/api/evscan", HTTP_POST, handleApiEvScan);
      server.on("/api/wifi_scan", HTTP_GET, handleWifiScan);
      server.on("/api/wifi_nets", HTTP_GET, handleWifiNetsGet);
      server.on("/api/wifi_nets/add", HTTP_POST, handleWifiNetsAdd);
      server.on("/api/wifi_nets/update", HTTP_POST, handleWifiNetsUpdate);
      server.on("/api/wifi_nets/remove", HTTP_POST, handleWifiNetsRemove);
      server.on("/api/developer/login", HTTP_POST, handleDeveloperLogin);
      server.on("/api/developer/canlog", HTTP_GET, handleCanLogStatus);
      server.on("/api/developer/canwatch", HTTP_GET, handleCanWatch);
      server.on("/api/developer/canwatch/reset", HTTP_POST, handleCanWatchReset);
      server.on("/api/developer/replay", HTTP_POST, handleReplaySend);
      server.on("/api/developer/replay/arm", HTTP_POST, handleReplayArm);
      server.on("/api/developer/replay/disarm", HTTP_POST, handleReplayDisarm);
      server.on("/api/developer/vin_probe", HTTP_POST, handleVinProbe);
      server.on("/api/vin_probe", HTTP_POST, handleVinProbePublic);
      server.on("/api/test_avn", HTTP_POST, handleTestAvn);
      server.on("/api/link", HTTP_GET, handleLinkStatus);
  server.on("/api/modem_probe", HTTP_POST, handleModemProbeStart);
  server.on("/api/modem_probe", HTTP_GET, handleModemProbe);
      server.on("/api/modem_power", HTTP_POST, handleModemPower);
      server.on("/api/trips", HTTP_GET, handleTripsList);
      server.on("/api/charges", HTTP_GET, handleChargesList);
      server.on("/api/climate", HTTP_GET, handleClimateList);
      server.on("/api/trips/clear", HTTP_POST, handleTripsClear);
      server.on("/api/charges/clear", HTTP_POST, handleChargesClear);
      server.on("/api/climate/clear", HTTP_POST, handleClimateClear);
      server.on("/api/tariff", HTTP_POST, handleTariffSet);
      server.on("/reboot", HTTP_POST, handleReboot);
      server.on("/api/developer/canlog/start", HTTP_POST, handleCanLogStart);
      server.on("/api/developer/canlog/stop", HTTP_POST, handleCanLogStop);
      server.on("/api/developer/canlog/clear", HTTP_POST, handleCanLogClear);
      server.on("/api/developer/canlog/download", HTTP_GET, handleCanLogDownload);
      server.on("/ota", handleOtaPage);
      server.on("/ota_update", HTTP_POST, handleOtaResult, handleOtaUpload);
      server.on("/setup_choose", HTTP_POST, handleSetupChoose);
  server.on("/api/setup_info", HTTP_GET, handleSetupInfo);
  server.on("/settings", handleSettings);
      server.on("/settings_save", HTTP_POST, handleSettingsSave);
      server.on("/api/wifi_profiles", HTTP_POST, handleWifiProfilesSave);
      // Commands are POST-only so a malicious page cannot trigger them via
      // <img src="http://leaf.local/lock"> style CSRF (GET) requests
      server.on("/refresh", HTTP_POST, handleRefresh);
      server.on("/hvac_on", HTTP_POST, handleHvacOn);
      server.on("/hvac_off", HTTP_POST, handleHvacOff);
      server.on("/charge_on", HTTP_POST, handleChargeOn);
      server.on("/charge_off", HTTP_POST, handleChargeOff);
      server.on("/unlock", HTTP_POST, handleUnlock);
      server.on("/lock", HTTP_POST, handleLock);
      server.on("/lights", HTTP_POST, handleLights);
      server.on("/hornlights", HTTP_POST, handleHornLights);
      server.on("/rhloff", HTTP_POST, handleRhlOff);
      server.onNotFound([]() {
        const String& path = server.uri();
        if (server.method() == HTTP_GET &&
            (path == "/refresh" || path == "/hvac_on" || path == "/hvac_off" ||
             path == "/charge_on" || path == "/charge_off" || path == "/unlock" ||
             path == "/lock" || path == "/lights" || path == "/hornlights" ||
             path == "/rhloff")) {
          server.sendHeader("Allow", "POST");
          server.send(405, "application/json", "{\"error\":\"method_not_allowed\"}");
          return;
        }
        // Which interface this request arrived on. The board's own DNS answers
        // every name with the AP address, so a browser on the access point can
        // reach this handler with any Host header; it has to end up on the UI.
        IPAddress iface = server.client().localIP();
        bool fromAp = (iface == WiFi.softAPIP()) && (WiFi.getMode() & WIFI_AP) != 0;

        if ((captivePortalActive || fromAp) && server.method() == HTTP_GET) {
          // Captive-portal detection probes get a bare 204. Redirecting them to
          // the UI used to make Android open its CaptivePortalLogin window,
          // which has a system swipe-to-refresh that page JS cannot disable
          // (and its pull-down reloaded the setup page). With a 204 Android
          // marks the network as "no portal" and the user opens the setup page
          // in a normal browser instead, where the PTR block works.
          const String& uri = server.uri();
          bool probe = uri == "/generate_204" || uri == "/gen_204" ||
                       uri == "/hotspot-detect.html" || uri == "/library/test/success.html" ||
                       uri == "/ncsi.txt" || uri == "/connecttest.txt" ||
                       uri == "/canonical.html" || uri == "/success.txt";
          if (probe) {
            server.send(204, "text/plain", "");
            return;
          }
          String host = server.hostHeader();
          bool foreignHost = host.length() > 0 &&
                             host != WiFi.softAPIP().toString() &&
                             host != "leaf.local" &&
                             host != String(getHostName()) &&
                             host != String(getHostName()) + ".local";
          if (foreignHost) {
            // A browser typed a real domain: bring it to the UI (the page's own
            // PTR block applies there, unlike the system portal window)
            server.sendHeader("Location", String("http://") + WiFi.softAPIP().toString() + "/", true);
            server.send(302, "text/plain", "");
            return;
          }
        }
        server.send(404, "text/plain", "Not found");
      });
      server.begin();
      // From now on the board answers name lookups itself, per interface: the
      // access point gets the AP address, the house network only the board's own
      // name. The old DNSServer wildcard had to stay off whenever the STA was up
      // because it handed out 192.168.4.1 for every name to anyone who asked.
      syncCaptiveDns();
  }
  serverApiSetCommandHandler(handleServerCommand);
  serverApiBegin();
  loopHeartbeatMs = millis();
  setupComplete = true;
}

// Мини-журнал зависаний цикла объявлен выше (recordStall), рядом с остальной
// диагностикой: он нужен и обработчику /api/status.

void loop() {
  gLoopBeat++;
  loopHeartbeatMs = millis();
  {
    // Low-water mark of the heap: the board runs with ~38 KB free on T-2CAN,
    // so any single request that eats a big block shows up here.
    uint32_t freeNow = ESP.getFreeHeap();
    if (freeNow < heapMin) heapMin = freeNow;
  }
  {
    uint32_t nowTick = loopHeartbeatMs;
    uint32_t gap = nowTick - lastLoopTickMs;
    if (lastLoopTickMs != 0 && gap > maxLoopGapMs) maxLoopGapMs = gap;
    // Record every stall above 400 ms with the phase that was running. This is
    // what tells "the board rebooted" apart from "one subsystem blocked the
    // loop for 3 s while the page waited".
    if (lastLoopTickMs != 0 && gap > 400UL) recordStall(gap, crashPhase);
    lastLoopTickMs = nowTick;
  }
  static uint16_t lastPublishedHvacMinutes = 0;
  // Deferred server firmware update from the net page (see handleServerFirmwareUpdate).
  if (serverFwUpdateAtMs != 0 && (long)(millis() - serverFwUpdateAtMs) >= 0) {
    serverFwUpdateAtMs = 0;
    if (!otaInProgress) serverApiFirmwareUpdateNow();
  }
  // Signed compare handles millis() wraparound; no reboot during OTA upload
  if (rebootPendingAt != 0 && !otaInProgress && (long)(millis() - rebootPendingAt) >= 0) {
    Serial.println("### Rebooting after settings save ###");
    // An open trip is persisted in RTC and must wait for a fresh READY OFF
    // edge after reboot; do not manufacture a boundary here.
    recordSoftwareRestart(rebootPendingReason);
    delay(100);
    ESP.restart();
  }
  PHASE(1);
  server.handleClient();
  // No DNS polling: AsyncUDP delivers queries through its own callback.
  // Settings changed by the server arrive in the network task, which never
  // touches the radio itself; it only flags the change and the radio is
  // re-applied here, in the same task that owns it.
  if (cfgRadioPending()) {
    cfgRadioClear();
    applyNetworkSettingsNow();
  }
  PHASE(3);
  modemTick();
  simTrafficTick();
  if (wifiEnabled && WiFi.status() == WL_CONNECTED) {
    if (!arduinoOtaBegun) setupArduinoOTA();
    if (arduinoOtaBegun) ArduinoOTA.handle();
  }
  if (!otaInProgress) {
    PHASE(5);
    canMaintainBus();
    readAndHandleCANMessage();
    manageEvCAN();
    PHASE(8);
    manageBmsDiagnostics(millis());
    manageVinQuery(millis());
    manageVinObdProbe(millis());
    manageUdsTier1(millis());
    PHASE(11);
    tripLogTick();
    // CAN-сессии для разбора: пишутся, пока машина живёт (поездка, климат,
    // зарядка) и ещё 5 минут после; затем уходят на сервер и удаляются.
    // Включаются только настройкой «Запись CAN-логов»: на серийной машине
    // они зря жгли flash и трафик SIM.
    if (getRemoteTransport() == RemoteTransport::SERVER) {
      canLoggerAutoTick(tripLogSessionActive() && getCanLogEnabled());
    }
    // clients stayed on "no" through whole charges when the gateway slept.
    // When the CAR-CAN flag is active it drives the publishing itself (with
    // the detailed states); only fill the gap when it is silent.
    PHASE(13);
    CanSeqResult seqRes = manageCANSequence(millis());
    if (seqRes == CanSeqResult::WAKE_SUCCESS) {
        Serial.println("### Car is awake! ###");
        bmsRequestImmediateBurst();
    } else if (seqRes == CanSeqResult::WAKE_TIMEOUT) {
        Serial.println("### Car wake timeout! ###");
    } else if (seqRes == CanSeqResult::SEQUENCE_FINISHED) {
        Serial.println("### Sequence Complete ###");
        // The gateway only answers diagnostics for a few seconds after the
        // command that woke it, so do not wait for the 5 s activity sample.
        bmsRequestImmediateBurst();
    }
    // Driver present: a lasting READY means the car is being used, so the
    // remote climate session must end (the OEM blower kept running through
    // drives and after parking). A short READY pulse caused by the climate
    // start itself waking the bus is deliberately ignored: 60 s of continuous
    // READY is the line between "BCM woke up" and "someone is driving".
    if (hvacReadyOnSinceMs != 0 &&
        (hvacTimerEndsMs != 0 || hvacDeadlineEpoch != 0) &&
        (long)(millis() - hvacReadyOnSinceMs) > 60000L) {
      hvacTimerEndsMs = 0;
      hvacDeadlineEpoch = 0;
      hvacTimerStopPending = true;
      hvacReadyOnSinceMs = 0;   // release once; no repeat while the drive lasts
      Serial.println("### HVAC: car READY (driver), releasing remote climate ###");
    }
    // One authoritative expiry check: the epoch deadline wins (it survives
    // reboots and clock re-syncs); hvacDeadlineElapsed() rebuilds the local
    // millisecond deadline when the epoch says the session is still running.
    if ((hvacTimerEndsMs != 0 || hvacDeadlineEpoch != 0) && hvacDeadlineElapsed()) {
      hvacTimerEndsMs = 0;
      hvacDeadlineEpoch = 0;
      hvacTimerStopPending = true;
    }
    uint16_t remainingMinutes = hvacTimerRemainingMinutes();
    if (remainingMinutes != lastPublishedHvacMinutes) {
      lastPublishedHvacMinutes = remainingMinutes;
    }
    if (hvacTimerStopPending && activeSequence == CanSequence::NONE &&
        startSequence(CanSequence::HVAC_OFF, millis(), "hvac_timer")) {
      hvacTimerStopPending = false;
      Serial.println("### HVAC timer expired: OFF command started ###");
    }
    // Sustain a running remote climate session (OEM TCU heartbeat). Bounded by
    // the user-requested timer so the 12 V battery is never drained forever.
    // Start/keep the heartbeat from the accepted remote request itself. Do
    // not wait for 0x54B to confirm HVAC ON: the BCM can still be in its
    // starting state, and without heartbeat it drops the request.
    // hvacDeadlineElapsed() above has already rebuilt hvacTimerEndsMs from the
    // restored epoch deadline, so after a reboot the bounded session keeps its
    // heartbeat only until the original expiry moment.
    manageHvacSessionKeepalive(millis(), hvacTimerEndsMs != 0);
  }
  hvacOnFrameTick();
  PHASE(15);
  manageWiFi();
  // Связь с собственным сервером: состояние, очередь команд, история.
  if (!otaInProgress && getRemoteTransport() == RemoteTransport::SERVER) {
    PHASE(16);
    serverApiTick();          // один раз поднимает сетевой поток
  }
  // Команды с сервера исполняются здесь, в основном цикле: CAN, веб-сервер и
  // кнопки никогда не ждут TLS-рукопожатия.
  PHASE(17);
  serverApiCommandPump();
  PHASE(18);
  processSerialInput();
  PHASE(19);
  managePendingPublishes();
  PHASE(20);
  manageChargeLimit();
  PHASE(21);  // tail: power save

  // --- Power save: deep sleep after idle period ---
  // Never sleep while charging or running remote climate
  bool callControlKeepsAwake = getModemEnable() && getModemCallEnabled();
  if (getSleepEnabled() && !callControlKeepsAwake && !canLoggerIsRecording() &&
      !otaInProgress && activeSequence == CanSequence::NONE &&
       !isChargingNow && !tripLogIsCharging() && !isHvacOn &&
       !(evCanLastFrameAgeSec() < 30UL && evCanChargeLimitAmps() > 0.0f &&
         evData.packDataValid && evData.packCurrent < -0.5f) &&
      !tripLogSessionActive()) {
    static unsigned long lastIdleTickMs = 0;
    unsigned long now = millis();
    if (lastIdleTickMs == 0) lastIdleTickMs = now;
    if (now - lastIdleTickMs >= 1000) {
      uint32_t secs = (now - lastIdleTickMs) / 1000;
      rtcState.idleSec += secs;
      lastIdleTickMs += secs * 1000UL;
    }

    // 180 s: enough for the first CAN refresh + reconnect + full metric sync
    // even on the modem link, where the reconnect alone can take ~10 s.
    const unsigned long WAKE_GRACE_MS = 180000;
    bool graceOver = !wokeFromTimer || (millis() >= WAKE_GRACE_MS);

    if (graceOver && rtcState.idleSec >= (uint64_t)getSleepAfterHours() * 3600ULL) {
      // Через 7 суток простоя просыпаемся реже (параметр «медленное пробуждение»).
      uint64_t intervalMin = (rtcState.idleSec >= 168ULL * 3600ULL)
                             ? (uint64_t)getWakeSlowMinutes()
                             : (uint64_t)getWakeFastMinutes();
      Serial.printf("### Deep sleep: idle %llu s, wake in %llu min ###\n",
                    (unsigned long long)rtcState.idleSec,
                    (unsigned long long)intervalMin);
      // The open trip is persisted in RTC and remains open across sleep.
      modemPowerOffNow();
      saveToRtc();
      esp_sleep_enable_timer_wakeup(intervalMin * 60ULL * 1000000ULL);
      delay(100);
      esp_deep_sleep_start();
    }
  }
}
