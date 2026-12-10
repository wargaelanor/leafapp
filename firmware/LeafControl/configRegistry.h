#ifndef CONFIG_REGISTRY_H
#define CONFIG_REGISTRY_H

#include <Arduino.h>

// Single source of truth for every setting the board can be asked to change.
//
// The list of settings used to exist three times - what the board reported to
// the server (sendConfig), what it accepted back (applyConfig) and what the web
// UI rendered - and the three never agreed. A phone on the server could edit
// only a fraction of the board: some controls sent keys the board silently
// dropped, others (ap_ssid, ui_lite, the A7670 block, the call numbers,
// climate_minutes, tz_offset, ...) had no control at all, and a couple that
// were shown (host_name, sim_limit_mb) were never reported, so they always
// looked empty.
//
// One table defines each setting once: canonical key, legacy aliases, type,
// label, bounds or options, and the functions that read and write it. The board
// sends that description together with its current values, the server stores and
// returns it unchanged, and the admin page builds its form straight from it.
// Adding a setting is one row - the server and the UI pick it up with no other
// change, which is the point: nothing here may be mirrored elsewhere.
enum CfgType {
  CFG_BOOL = 0,   // 0/1
  CFG_INT = 1,    // integer within [min,max]
  CFG_ENUM = 2,   // integer with a fixed option list
  CFG_STR = 3,    // free text
  CFG_PASS = 4,   // secret: presence is reported, never the value
  CFG_DOUBLE = 5  // decimal number (tariffs)
};

struct CfgItem {
  const char* key;      // canonical JSON key - the name set_config uses
  const char* aliases;  // legacy names still accepted, '|' separated, or ""
  CfgType type;
  const char* label;    // text for the form
  const char* hint;     // short help line, may be ""
  int min, max;         // CFG_INT bounds (0/0 when unbounded)
  const char* options;  // CFG_ENUM: "value=Label;value=Label"
  uint8_t group;        // section index for the UI
  bool radio;           // needs the network radio re-applied after a change
  void (*read)(String& out);       // appends a JSON value token
  bool (*write)(const char* text); // applies dequoted text; empty = unchanged
};

// Table order is display order.
const CfgItem* cfgTable(uint8_t* count);
int cfgCount();
const char* cfgGroupName(uint8_t group);

// Index of a setting by canonical key or alias, or -1.
int cfgIndexOf(const char* key);

// Append the current value of one setting as a JSON value token. Secrets append
// "true"/"false" (is a value stored), never the value itself.
void cfgValueJson(int index, String& out);

// The snapshot the board sends to the server, in three `"name":...` fragments
// (no enclosing braces) so the caller can add fw/board around them:
//   cfgSchemaJson  - what every setting is: key, type, label, hint, range, options.
//   cfgValuesJson  - what every setting currently is.
//   cfgGroupsJson  - the section titles the schema's group index refers to.
// The admin form is built from these, so the server never needs to know any
// setting by name: add a row to the table and it appears everywhere.
void cfgSchemaJson(String& out);
void cfgValuesJson(String& out);
void cfgGroupsJson(String& out);

// Apply one setting. Returns false when the value was rejected (bad range, NVS
// or setter failure) so the caller can report it instead of pretending.
bool cfgApply(int index, const char* text);

// True if this setting has any pending radio change to apply (set by cfgApply on
// rows marked radio; consumed by loop()).
bool cfgRadioPending();
void cfgRadioClear();

#endif
