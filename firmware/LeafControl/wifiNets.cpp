#include "wifiNets.h"
#include "configuration.h"
#include <Preferences.h>

// NVS layout: one blob in the existing "config" namespace.
//
// The partition is 20 KB and already carries eleven namespaces, and NVS stores
// a blob as 32-byte items inside a single page. So the list is length-prefixed
// (real networks use a dozen bytes each, not the 122-byte worst case) and the
// total is capped: exceeding the cap is reported to the user instead of
// silently dropping the entry, which is exactly how the old fixed keys used to
// lose settings.
static const char* kNvsNamespace = "config";
static const char* kNvsKey = "wifi_nets";
static const uint16_t kBlobMagic = 0x574E;  // 'W' 'N'
static const uint8_t kBlobVersion = 1;
static const size_t kBlobBudget = 1500;  // ~47 items, one NVS page

static WifiNet gNets[WIFI_NET_MAX];
static uint8_t gCount = 0;

// The list is written from two tasks: the web handlers run in the loop task,
// while "ssid"/"password" pushed down by the server are applied in the network
// task. Without a lock, a save could pack a half-shifted list after a concurrent
// remove, and NVS would then hold a blob the board refuses to read at boot.
// A recursive mutex is used because wifiNetsInit() calls wifiNetsSave().
static SemaphoreHandle_t netsMutex() {
  static SemaphoreHandle_t mtx = nullptr;
  if (!mtx) mtx = xSemaphoreCreateRecursiveMutex();
  return mtx;
}

class Lock {
 public:
  Lock() {
    SemaphoreHandle_t m = netsMutex();
    if (m) xSemaphoreTakeRecursive(m, portMAX_DELAY);
    m_mtx = m;
  }
  ~Lock() {
    if (m_mtx) xSemaphoreGiveRecursive(m_mtx);
  }

 private:
  SemaphoreHandle_t m_mtx;
};

static void copyField(char* dst, size_t dstSize, const char* src) {
  strncpy(dst, src ? src : "", dstSize - 1);
  dst[dstSize - 1] = '\0';
}

// Serialises up to `count` entries into buf. Returns the byte length, or 0 when
// the result would not fit the NVS budget or the buffer.
static size_t packBlob(uint8_t* buf, size_t cap, uint8_t count) {
  // count may be one larger than gCount: blobFits() probes the list a pending
  // add would produce, with that entry already written at gNets[gCount].
  if (count > WIFI_NET_MAX || cap < 4) return 0;
  size_t n = 0;
  buf[n++] = (uint8_t)(kBlobMagic >> 8);
  buf[n++] = (uint8_t)(kBlobMagic & 0xFF);
  buf[n++] = kBlobVersion;
  buf[n++] = count;
  for (uint8_t i = 0; i < count; i++) {
    size_t ln = strlen(gNets[i].name), ls = strlen(gNets[i].ssid),
           lp = strlen(gNets[i].pass);
    if (n + 3 + ln + ls + lp > cap || n + 3 + ln + ls + lp > kBlobBudget) return 0;
    buf[n++] = (uint8_t)ln;
    memcpy(buf + n, gNets[i].name, ln); n += ln;
    buf[n++] = (uint8_t)ls;
    memcpy(buf + n, gNets[i].ssid, ls); n += ls;
    buf[n++] = (uint8_t)lp;
    memcpy(buf + n, gNets[i].pass, lp); n += lp;
  }
  return n;
}

static bool unpackBlob(const uint8_t* buf, size_t len) {
  if (len < 4) return false;
  if (((uint16_t)(buf[0] << 8) | buf[1]) != kBlobMagic) return false;
  if (buf[2] != kBlobVersion) return false;
  uint8_t count = buf[3];
  if (count > WIFI_NET_MAX) return false;
  size_t n = 4;
  // Filled straight into gNets instead of a local array: thirty entries are
  // 3.7 KB, and the loop task stack is only 8 KB, so a stack copy here was a
  // crash waiting to happen. This runs only from wifiNetsInit(), where gCount
  // starts at 0, so a rejected blob cannot corrupt a working list.
  for (uint8_t i = 0; i < count; i++) {
    if (n + 3 > len) { gCount = 0; return false; }
    uint8_t ln = buf[n++], ls = buf[n++], lp = buf[n++];
    if (n + ln + ls + lp > len) { gCount = 0; return false; }
    if (ln >= WIFI_NET_NAME_LEN || ls >= WIFI_NET_SSID_LEN || lp >= WIFI_NET_PASS_LEN) {
      gCount = 0;
      return false;
    }
    memcpy(gNets[i].name, buf + n, ln); gNets[i].name[ln] = '\0'; n += ln;
    memcpy(gNets[i].ssid, buf + n, ls); gNets[i].ssid[ls] = '\0'; n += ls;
    memcpy(gNets[i].pass, buf + n, lp); gNets[i].pass[lp] = '\0'; n += lp;
    if (gNets[i].ssid[0] == '\0') { gCount = 0; return false; }
  }
  gCount = count;
  return true;
}

// Would the list still fit NVS?
static bool blobFits(uint8_t count) {
  static uint8_t probe[kBlobBudget];
  return packBlob(probe, sizeof(probe), count) != 0;
}

// The three legacy keys (ssid/password, ssid2/..., ssid3/...) are the only
// source for a board that has never seen this build, so its saved networks
// survive the update instead of having to be typed in again.
static void migrateLegacyProfiles() {
  const char* ssids[3] = {getWifiSSID(), getWifiSSID2(), getWifiSSID3()};
  const char* passes[3] = {getWifiPassword(), getWifiPassword2(), getWifiPassword3()};
  char label[WIFI_NET_NAME_LEN];
  for (uint8_t i = 0; i < 3; i++) {
    if (!ssids[i] || ssids[i][0] == '\0') continue;
    if (gCount >= WIFI_NET_MAX) break;
    snprintf(label, sizeof(label), "Сеть %u", (unsigned)(gCount + 1));
    copyField(gNets[gCount].name, WIFI_NET_NAME_LEN, label);
    copyField(gNets[gCount].ssid, WIFI_NET_SSID_LEN, ssids[i]);
    copyField(gNets[gCount].pass, WIFI_NET_PASS_LEN, passes[i] ? passes[i] : "");
    gCount++;
  }
}

void wifiNetsInit() {
  Preferences prefs;
  bool opened = prefs.begin(kNvsNamespace, true);
  if (opened) {
    size_t len = prefs.getBytesLength(kNvsKey);
    if (len > 0 && len <= kBlobBudget) {
      static uint8_t buf[kBlobBudget];
      prefs.getBytes(kNvsKey, buf, len);
      prefs.end();
      if (unpackBlob(buf, len)) {
        Serial.printf("[wifi] %u saved network(s) loaded\n", (unsigned)gCount);
        return;
      }
      Serial.println("[wifi] saved network list unreadable, falling back to legacy keys");
    } else if (len > kBlobBudget) {
      Serial.println("[wifi] saved network list too large, falling back to legacy keys");
    }
    prefs.end();
  } else {
    Serial.println("[wifi] NVS unavailable, keeping saved networks in RAM only");
  }

  migrateLegacyProfiles();
  if (gCount > 0) {
    Serial.printf("[wifi] migrated %u legacy profile(s)\n", (unsigned)gCount);
    wifiNetsSave();
  }
}

uint8_t wifiNetsCount() { return gCount; }

const char* wifiNetsName(uint8_t i) { return i < gCount ? gNets[i].name : ""; }
const char* wifiNetsSsid(uint8_t i) { return i < gCount ? gNets[i].ssid : ""; }
const char* wifiNetsPass(uint8_t i) { return i < gCount ? gNets[i].pass : ""; }

int wifiNetsFindSsid(const char* ssid) {
  if (!ssid || !ssid[0]) return -1;
  for (uint8_t i = 0; i < gCount; i++) {
    if (!strcmp(gNets[i].ssid, ssid)) return (int)i;
  }
  return -1;
}

bool wifiNetsAdd(const char* name, const char* ssid, const char* pass) {
  if (!ssid || ssid[0] == '\0') return false;
  if (strlen(ssid) >= WIFI_NET_SSID_LEN) return false;
  if (pass && strlen(pass) >= WIFI_NET_PASS_LEN) return false;
  if (name && strlen(name) >= WIFI_NET_NAME_LEN) return false;
  Lock lk;
  if (gCount >= WIFI_NET_MAX) return false;
  if (wifiNetsFindSsid(ssid) >= 0) return false;

  // Write the slot first, then measure: blobFits() reads the entries, so the
  // pending one has to be there to be counted. The slot is past the end of the
  // live list, so a rejected add leaves nothing behind.
  copyField(gNets[gCount].name, WIFI_NET_NAME_LEN,
            (name && name[0]) ? name : ssid);
  copyField(gNets[gCount].ssid, WIFI_NET_SSID_LEN, ssid);
  copyField(gNets[gCount].pass, WIFI_NET_PASS_LEN, pass ? pass : "");
  if (!blobFits((uint8_t)(gCount + 1))) {
    memset(&gNets[gCount], 0, sizeof(gNets[gCount]));
    Serial.println("[wifi] no room left for another network");
    return false;
  }
  gCount++;
  return true;
}

bool wifiNetsUpsert(const char* ssid, const char* pass) {
  if (!ssid || ssid[0] == '\0') return false;
  Lock lk;
  int existing = wifiNetsFindSsid(ssid);
  if (existing < 0) return wifiNetsAdd(nullptr, ssid, pass);
  // Keep the stored key when the caller did not send one: an empty password
  // field in a form means "unchanged", not "this network is open".
  return wifiNetsUpdate((uint8_t)existing, nullptr, ssid,
                        (pass && pass[0]) ? pass : wifiNetsPass((uint8_t)existing));
}

// Slot-oriented writes for the legacy names ("ssid", "ssid2", "ssid3"), which
// have always meant "the Nth saved network" rather than "whichever entry
// happens to hold this SSID". The serial CLI and the config the server pushes
// use these, so both keep the same meaning they had before the list existed.
bool wifiNetsSetSsid(uint8_t slot, const char* ssid) {
  if (!ssid || slot >= WIFI_NET_MAX) return false;
  if (ssid[0] == '\0') {
    // Empty value: the legacy keys used to switch that profile off.
    Lock lk;
    return slot < gCount ? wifiNetsRemove(slot) : false;
  }
  if (strlen(ssid) >= WIFI_NET_SSID_LEN) return false;
  Lock lk;
  int existing = wifiNetsFindSsid(ssid);

  if (slot >= gCount) {
    // Nothing saved at this position yet: append into the list. It may land a
    // slot earlier than the number typed, which is what the priority order
    // means anyway; a duplicate is the one case that must fail.
    if (existing >= 0) return false;
    return wifiNetsAdd(nullptr, ssid, "");
  }

  if (existing >= 0 && (uint8_t)existing != slot) return false;  // duplicate
  if (!strcmp(gNets[slot].ssid, ssid)) return true;  // already set

  // The password key is separate in both the CLI and the server config, and it
  // may arrive before or after the SSID. Clearing it here would lose a key the
  // user typed seconds earlier, so it stays: the same trade-off the old fixed
  // keys had, and an authentication failure is still reported in /api/status.
  char label[WIFI_NET_NAME_LEN];
  snprintf(label, sizeof(label), "Сеть %u", (unsigned)(slot + 1));
  copyField(gNets[slot].ssid, WIFI_NET_SSID_LEN, ssid);
  if (gNets[slot].name[0] == '\0') copyField(gNets[slot].name, WIFI_NET_NAME_LEN, label);
  return blobFits(gCount);
}

bool wifiNetsSetPass(uint8_t slot, const char* pass) {
  if (!pass) return false;
  if (strlen(pass) >= WIFI_NET_PASS_LEN) return false;
  Lock lk;
  if (slot >= gCount) return false;
  copyField(gNets[slot].pass, WIFI_NET_PASS_LEN, pass);
  return blobFits(gCount);
}

bool wifiNetsUpdate(uint8_t i, const char* name, const char* ssid, const char* pass) {
  if (!ssid || ssid[0] == '\0') return false;
  if (strlen(ssid) >= WIFI_NET_SSID_LEN) return false;
  if (pass && strlen(pass) >= WIFI_NET_PASS_LEN) return false;
  if (name && strlen(name) >= WIFI_NET_NAME_LEN) return false;
  Lock lk;
  if (i >= gCount) return false;
  int other = wifiNetsFindSsid(ssid);
  if (other >= 0 && (uint8_t)other != i) return false;  // duplicate SSID

  WifiNet saved = gNets[i];
  // Three cases, kept distinct because the settings form and the legacy app
  // both come through here: a real name is stored, no name at all (nullptr,
  // what the upsert path passes for an unchanged SSID) keeps the label the user
  // chose, and an explicitly cleared field falls back to the SSID. Collapsing
  // the second case into the third relabelled "Гараж" to its network name on
  // every save from the Android app.
  if (name && name[0]) {
    copyField(gNets[i].name, WIFI_NET_NAME_LEN, name);
  } else if (name) {
    copyField(gNets[i].name, WIFI_NET_NAME_LEN, ssid);
  } else if (gNets[i].name[0] == '\0') {
    copyField(gNets[i].name, WIFI_NET_NAME_LEN, ssid);
  }
  copyField(gNets[i].ssid, WIFI_NET_SSID_LEN, ssid);
  copyField(gNets[i].pass, WIFI_NET_PASS_LEN, pass ? pass : "");
  if (!blobFits(gCount)) {
    gNets[i] = saved;
    return false;
  }
  return true;
}

bool wifiNetsRemove(uint8_t i) {
  Lock lk;
  if (i >= gCount) return false;
  for (uint8_t k = i; k + 1 < gCount; k++) gNets[k] = gNets[k + 1];
  gCount--;
  memset(&gNets[gCount], 0, sizeof(gNets[gCount]));
  return true;
}

bool wifiNetsSave() {
  Lock lk;
  static uint8_t buf[kBlobBudget];
  size_t len = packBlob(buf, sizeof(buf), gCount);
  if (len == 0) {
    Serial.println("[wifi] network list does not fit storage");
    return false;
  }
  // NVS appends instead of overwriting, so writing an unchanged list wears the
  // partition out for nothing - and this runs on every add/edit/delete plus the
  // legacy-key mirror. Compare against what is stored and skip when equal.
  static uint8_t lastSaved[kBlobBudget];
  static size_t lastLen = 0;
  if (lastLen == len && memcmp(lastSaved, buf, len) == 0) return true;

  Preferences prefs;
  if (!prefs.begin(kNvsNamespace, false)) {
    Serial.println("[wifi] NVS write failed (begin)");
    return false;
  }
  size_t written = prefs.putBytes(kNvsKey, buf, len);
  prefs.end();
  if (written != len) {
    Serial.printf("[wifi] NVS write failed (%u of %u bytes) - partition full?\n",
                  (unsigned)written, (unsigned)len);
    return false;
  }
  memcpy(lastSaved, buf, len);
  lastLen = len;
  // Mirror the first three entries into the legacy keys. The device report the
  // board sends to the server still reads getWifiSSID() and friends, and a
  // board that has been edited through the new UI would otherwise keep
  // reporting the network it joined on the day it was flashed.
  setWifiSSID(gCount > 0 ? gNets[0].ssid : "");
  setWifiPassword(gCount > 0 ? gNets[0].pass : "");
  setWifiSSID2(gCount > 1 ? gNets[1].ssid : "");
  setWifiPassword2(gCount > 1 ? gNets[1].pass : "");
  setWifiSSID3(gCount > 2 ? gNets[2].ssid : "");
  setWifiPassword3(gCount > 2 ? gNets[2].pass : "");
  Serial.printf("[wifi] saved %u network(s)\n", (unsigned)gCount);
  return true;
}

void wifiNetsClear() {
  gCount = 0;
  memset(gNets, 0, sizeof(gNets));
  Preferences prefs;
  if (prefs.begin(kNvsNamespace, false)) {
    prefs.remove(kNvsKey);
    prefs.end();
  }
}
