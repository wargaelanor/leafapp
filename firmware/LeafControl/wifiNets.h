#ifndef WIFI_NETS_H
#define WIFI_NETS_H

#include <Arduino.h>

// Saved Wi-Fi networks the board may join, in priority order.
//
// The old build kept three fixed NVS keys (ssid/password, ssid2/..., ssid3/...).
// That capped the user at three networks and made "add another one" impossible.
// The whole list now lives in ONE blob under the existing "config" namespace:
// the NVS partition is only 20 KB and already holds eleven namespaces, so
// adding thirty short keys or a new namespace would risk the silent
// save-failures this board has had before. One blob is also written and read
// atomically, so a power cut cannot leave half the list updated.
//
// RAM: the entries live in .bss (not the heap). The heap on this board is the
// scarce resource (TLS runs out of it), while DRAM has ~240 KB free.
#define WIFI_NET_MAX 30
#define WIFI_NET_NAME_LEN 25
#define WIFI_NET_SSID_LEN 33
#define WIFI_NET_PASS_LEN 65

struct WifiNet {
  char name[WIFI_NET_NAME_LEN];  // label chosen by the user, for the UI
  char ssid[WIFI_NET_SSID_LEN];
  char pass[WIFI_NET_PASS_LEN];
};

// Loads the list from NVS, migrating the three legacy profiles on first run.
void wifiNetsInit();

// Number of stored networks (0 = Wi-Fi station mode disabled).
uint8_t wifiNetsCount();

// Returns "" for an out-of-range index.
const char* wifiNetsName(uint8_t i);
const char* wifiNetsSsid(uint8_t i);
const char* wifiNetsPass(uint8_t i);

// Adds a network at the end. Empty SSID, duplicates and a full list are
// rejected (false). Password may be empty for open networks.
bool wifiNetsAdd(const char* name, const char* ssid, const char* pass);

// Adds the SSID or updates the existing entry with it (pass == nullptr keeps
// the stored password). Used by the legacy wifi_ssid/wifi_ssid2/wifi_ssid3
// fields the Android app still sends, so both UIs write one store.
bool wifiNetsUpsert(const char* ssid, const char* pass);

// Position-oriented variant for the serial CLI and the config the server pushes
// down, where "ssid2" has always meant "the second saved network". Setting an
// SSID on the first free slot appends; setting one on an occupied slot replaces
// that entry and keeps its password. A duplicate SSID is rejected.
bool wifiNetsSetSsid(uint8_t slot, const char* ssid);

// Changes the password of an existing slot; slot must already hold a network
// (otherwise there is nothing to attach the password to).
bool wifiNetsSetPass(uint8_t slot, const char* pass);

// Replaces one entry in place, keeping its position in the priority order.
bool wifiNetsUpdate(uint8_t i, const char* name, const char* ssid, const char* pass);

// Removes the entry and shifts the rest up.
bool wifiNetsRemove(uint8_t i);

// Index of the entry matching this SSID, or -1.
int wifiNetsFindSsid(const char* ssid);

// Writes the list to NVS. False means the storage rejected it: the caller must
// tell the user instead of pretending the network was saved.
bool wifiNetsSave();

// Drops the stored list (factory reset).
void wifiNetsClear();

#endif
