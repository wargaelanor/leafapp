#include "evCanLeaf.h"
#include "vehicleProfile.h"
#include <SPI.h>
#include <Preferences.h>
#include "mcp2515.h"
#include "canLogger.h"
#include "canInterface.h"
#include "boardConfig.h"

// EV-CAN MCP2515 pins come from boardConfig.h: Port A on the T-2CAN, the
// external MCP2515 module on the T-Call.
#define EVCAN_SPI_SCLK BOARD_EVCAN_SPI_SCLK
#define EVCAN_SPI_MISO BOARD_EVCAN_SPI_MISO
#define EVCAN_SPI_MOSI BOARD_EVCAN_SPI_MOSI
#define EVCAN_SPI_CS   BOARD_EVCAN_SPI_CS
#define EVCAN_MCP_RST  BOARD_EVCAN_MCP_RST
#if BOARD_EVCAN_MCP_RST > 0
#define EVCAN_RST_BEGIN() pinMode(EVCAN_MCP_RST, OUTPUT)
#define EVCAN_RST_SET(v) digitalWrite(EVCAN_MCP_RST, (v))
#else
// RST tied to 3.3 V on this board (no spare GPIO).
#define EVCAN_RST_BEGIN() do {} while (0)
#define EVCAN_RST_SET(v) do {} while (0)
#endif

// 4 MHz is plenty for CAN traffic and survives long dupont wires better than
// the 10 MHz used on the internal T-2CAN bus.
static MCP2515* evCan = nullptr;
static bool evCanOk = false;
uint32_t canFramesA = 0;

// ---- Timing candidates -------------------------------------------------
// The board should carry a 16 MHz crystal, but clones and other revisions
// exist. Instead of trusting silkscreen or a datasheet, listen at every
// plausible clock/bitrate and keep the combination that actually decodes
// valid frames. Port A stays in listen-only mode for every candidate, so
// nothing is ever transmitted or acknowledged on the battery bus.
struct EvCanTiming {
  CAN_SPEED speed;
  CAN_CLOCK clock;
  const char* speedName;
  const char* clockName;
  uint8_t cnf1;
  uint8_t cnf2;
  uint8_t cnf3;
};

static const EvCanTiming kTimings[] = {
  {CAN_500KBPS, MCP_16MHZ, "500k", "16MHz",
   MCP_16MHz_500kBPS_CFG1, MCP_16MHz_500kBPS_CFG2, MCP_16MHz_500kBPS_CFG3},
  {CAN_500KBPS, MCP_8MHZ,  "500k", "8MHz",
   MCP_8MHz_500kBPS_CFG1, MCP_8MHz_500kBPS_CFG2, MCP_8MHz_500kBPS_CFG3},
  {CAN_500KBPS, MCP_20MHZ, "500k", "20MHz",
   MCP_20MHz_500kBPS_CFG1, MCP_20MHz_500kBPS_CFG2, MCP_20MHz_500kBPS_CFG3},
  {CAN_250KBPS, MCP_16MHZ, "250k", "16MHz",
   MCP_16MHz_250kBPS_CFG1, MCP_16MHz_250kBPS_CFG2, MCP_16MHz_250kBPS_CFG3},
  {CAN_250KBPS, MCP_8MHZ,  "250k", "8MHz",
   MCP_8MHz_250kBPS_CFG1, MCP_8MHz_250kBPS_CFG2, MCP_8MHz_250kBPS_CFG3},
  {CAN_250KBPS, MCP_20MHZ, "250k", "20MHz",
   MCP_20MHz_250kBPS_CFG1, MCP_20MHz_250kBPS_CFG2, MCP_20MHz_250kBPS_CFG3},
  {CAN_125KBPS, MCP_16MHZ, "125k", "16MHz",
   MCP_16MHz_125kBPS_CFG1, MCP_16MHz_125kBPS_CFG2, MCP_16MHz_125kBPS_CFG3},
  {CAN_125KBPS, MCP_8MHZ,  "125k", "8MHz",
   MCP_8MHz_125kBPS_CFG1, MCP_8MHz_125kBPS_CFG2, MCP_8MHz_125kBPS_CFG3},
  {CAN_125KBPS, MCP_20MHZ, "125k", "20MHz",
   MCP_20MHz_125kBPS_CFG1, MCP_20MHz_125kBPS_CFG2, MCP_20MHz_125kBPS_CFG3},
};
static const uint8_t kTimingCount = sizeof(kTimings) / sizeof(kTimings[0]);

static const uint32_t kScanWindowFastMs = 1500;  // per candidate while looking
static const uint32_t kScanWindowSlowMs = 2000;  // after a few empty passes
static const uint32_t kScanSlowAfterMs  = 120000UL;
// Locking needs only a short burst of decodable frames. The ZE1 EV-CAN
// broadcasts roughly 15-25 frames/s when awake: 25 frames inside a 500 ms
// window demanded ~50 fps and never fired on the real bus, so the receiver
// stayed "unlocked" mid-drive and the trip lost speed/odometer telemetry.
static const uint32_t kLockFrames       = 15;    // frames needed to accept a timing
static const uint32_t kAutoScanAfterMs  = 20000;
static const uint32_t kRescanIntervalMs = 300000UL;
// While nothing is locked the sweep must retry often: after a reboot the car
// can still be asleep, and the old 5-minute pause left EV-CAN deaf for minutes
// after it woke up (voltage/current showed "--" with both buses silent).
static const uint32_t kUnlockedRescanMs = 30000UL;
static const uint32_t kStaleLockSeconds = 60;    // locked but silent -> re-scan

#ifndef BOARD_EVCAN_START_TIMING
#define BOARD_EVCAN_START_TIMING 0
#endif
static uint8_t  activeTiming = BOARD_EVCAN_START_TIMING;
static bool     timingLocked = false;
static bool     scanActive = false;
static bool     scanCompleted = false;
static uint8_t  scannedInPass = 0;
static uint32_t scanPasses = 0;
static uint32_t lastScanEndMs = 0;
static uint8_t  scanCursor = 0;
static uint32_t scanWindowStart = 0;
static uint32_t scanWindowBaseline = 0;
static uint32_t scanStartedAt = 0;
static uint8_t  scanBestIndex = 0xFF;
static uint32_t scanBestFrames = 0;
static uint8_t  scanResults[kTimingCount];
static uint8_t  lastRxError = 0;
static uint8_t  lastTxError = 0;
static uint8_t  lastErrorFlags = 0;
static bool     chipLooksValid = false;
static bool     lastCfgWriteOk = true;
static uint8_t  emptySweeps = 0;
static uint32_t evHardResets = 0;
static uint32_t lastEvFrameMs = 0;
static bool     evFrameSeen = false;
static float    evSpeed = 0.0f;
static unsigned long evSpeedMs = 0;
static uint32_t lastErrRefreshMs = 0;
// Raw payloads of the frames that carry battery data, for remote decoding.
static uint8_t  rawPack1db[8];
static uint8_t  rawPack1dbLen = 0;
static uint8_t  rawTemp5c0[8];
static uint8_t  rawTemp5c0Len = 0;

// --- Charge stop MITM (OVMS approach) ---------------------------------------
// ZE1 has no 0x56E payload for stopping the charge: OVMS instead intercepts
// the LBC frame 0x1DB on EV-CAN and re-transmits a modified copy:
//   d[1] = (d[1] & 0xE0) | 0x02   Charging Mode Stop Request
//   d[6] = (d[6] + 1) % 4         PRUN counter
//   d[7] = leafcrc8(d[0..6])      CRC-8, poly 0x85, MSB-first, init 0
// (CRC verified against live frames: 02 20 B5 2A .. -> 0x44,
//  02 20 B9 AA .. -> 0x02.) Port A normally stays listen-only; while armed
// the MCP2515 is switched to normal mode for ~9 forwarded frames (~0.9 s at
// the 100 ms 0x1DB cadence) and returns to listen-only afterwards.
static uint8_t  mitmRemaining = 0;
static uint32_t mitmArmedAtMs = 0;
static bool     mitmNormalMode = false;
static uint32_t mitmSentTotal = 0;

// Charge limit from EV-CAN 0x1DC (>0 while a charger is connected, 0 while
// driving). Used by the charge detector instead of the vehicleOn flag.
static float evChargeLimitA = 0.0f;
static bool evChargeLimitSeen = false;

static uint8_t leafCrc8(const uint8_t* d, uint8_t len) {
  uint8_t crc = 0;
  for (uint8_t i = 0; i < len; i++) {
    crc ^= d[i];
    for (uint8_t bit = 0; bit < 8; bit++) {
      if (crc & 0x80) crc = (uint8_t)((crc << 1) ^ 0x85);
      else crc = (uint8_t)(crc << 1);
    }
  }
  return crc;
}

static void evCanMitmRestoreListenOnly() {
  if (!mitmNormalMode) return;
  if (evCan && evCan->setListenOnlyMode() == MCP2515::ERROR_OK) {
    mitmNormalMode = false;
  }
}

void evCanArmChargeStop() {
  if (!evCanOk) {
    Serial.println("EV-CAN: charge-stop MITM unavailable (chip not ready)");
    return;
  }
  // 25 replacements ≈ 2.5 s at the 100 ms 0x1DB cadence. OVMS uses 10 (~1 s),
  // but the VCM may need to see the stop bit for longer on some cars - and
  // the retry logic in manageChargeLimit() re-arms if the charge continues.
  mitmRemaining = 25;
  mitmArmedAtMs = millis();
  Serial.println("EV-CAN: charge-stop MITM armed (modified 0x1DB, 25 frames)");
}

bool evCanMitmActive() {
  return mitmRemaining > 0 || mitmNormalMode;
}

uint32_t evCanMitmSentCount() {
  return mitmSentTotal;
}

uint8_t evCanMitmArmedCount() {
  return mitmRemaining;
}

bool evCanMitmInNormalMode() {
  return mitmNormalMode;
}

float evCanChargeLimitAmps() {
  return evChargeLimitSeen ? evChargeLimitA : -1.0f;  // -1 = no 0x1DC yet
}

static void evCanMitmMaybeForward(const uint8_t* data, uint8_t len) {
  if (mitmRemaining == 0) return;
  if (millis() - mitmArmedAtMs > 3000) {
    // Nothing usable arrived within the arming window: give up cleanly.
    mitmRemaining = 0;
    evCanMitmRestoreListenOnly();
    return;
  }
  if (len < 8) return;  // a full frame is needed for the PRUN+CRC patch
  uint8_t out[8];
  memcpy(out, data, 8);
  out[1] = (out[1] & 0xE0) | 0x02;
  out[6] = (uint8_t)((out[6] + 1) % 4);
  out[7] = leafCrc8(out, 7);
  if (!mitmNormalMode) {
    if (evCan->setNormalMode() == MCP2515::ERROR_OK) {
      mitmNormalMode = true;
    } else {
      return;  // cannot transmit without normal mode; retry on the next frame
    }
  }
  struct can_frame outFrame = {};
  outFrame.can_id = 0x1DB;
  outFrame.can_dlc = 8;
  memcpy(outFrame.data, out, 8);
  if (evCan->sendMessage(&outFrame) == MCP2515::ERROR_OK) {
    mitmRemaining--;
    mitmSentTotal++;
    if (mitmRemaining == 0) {
      Serial.printf("EV-CAN: charge-stop MITM done (%lu sent total)\n",
                    (unsigned long)mitmSentTotal);
      evCanMitmRestoreListenOnly();
    }
  }
}

static void handleEvFrame(uint32_t id, uint8_t len, const uint8_t* data) {
  if (id == 0x5BC && len >= 5) {
    // LB_Remain_Capacity_GIDS: start bit 7, len 10, motorola -> byte0<<2 | byte1>>6
    int gids = (data[0] << 2) | (data[1] >> 6);
    // LB_Capacity_Deterioration_Rate (SOH): start bit 33, len 7, intel -> byte4>>1
    int soh = (data[4] >> 1) & 0x7F;
    // IT-CAN and EV-CAN both carry a 0x7D00 service variant that decodes to a
    // fake 500 GIDS. Port B already filters it; Port A needs the same rule.
    bool gidsFrame = !(data[0] == 0x7D && (data[1] & 0xC0) == 0x00);
    if (gidsFrame) handleEvGids(gids);
    handleEvSOH(soh);
  } else if (id == 0x1DB && len >= 4) {
    rawPack1dbLen = len > 8 ? 8 : len;
    memcpy(rawPack1db, data, rawPack1dbLen);
    // LB_Total_Voltage: start bit 23, len 10, 0.5V/bit -> byte2<<2 | byte3>>6
    int voltRaw = (data[2] << 2) | (data[3] >> 6);
    float voltage = voltRaw * 0.5f;
    // LB_Current: start bit 7, len 11 signed, 0.5A/bit -> byte0<<3 | byte1>>5
    int curRaw = (data[0] << 3) | (data[1] >> 5);
    if (curRaw & 0x400) curRaw -= 0x800; // sign-extend 11 bits
    // OVMS convention: battery output/discharge is positive, charge/regen negative.
    float current = curRaw * -0.5f;
    handleEvPackStatus(voltage, current);
    // AZE0/ZE0: SOC приборки лежит в этом же кадре, байт 4 (0..100 %).
    // На ZE1 там всегда 0, поэтому ветка включается только для AZE0.
    if (len >= 5) {
      uint8_t soc = data[4] & 0x7F;
      if (soc > 0 && soc <= 100) {
        // Отметку ставим всегда (это и есть автоопределение), а значение
        // применяем только когда профиль признан AZE0.
        leafNoteAze0Frame();
        if (!leafIsZe1()) handleEvInstrumentSOC((float)soc);
      }
    }
    // Charge-stop MITM: while armed, forward a modified copy of every LBC
    // frame (see evCanArmChargeStop).
    evCanMitmMaybeForward(data, len);
  } else if (id == 0x54C && len >= 7) {
    // OutsideAmbientTemperature: byte6, 0.5C/bit, offset -40 (OVMS xnl)
    float ambient = data[6] * 0.5f - 40.0f;
    if (data[6] != 0xFF) handleEvAmbient(ambient);
  } else if (id == 0x5BC && len >= 5) {
    // GIDS и SOH от LBC. На ZE0/AZE0 этот кадр живёт на EV-CAN; на ZE1 он же
    // приходит ретрансляцией по IT-CAN (декодер Port B обрабатывает его
    // отдельно). Значения одинаковые, поэтому повторная запись не вредна.
    int gids = (data[0] << 2) | (data[1] >> 6);
    int soh = (data[4] >> 1) & 0x7F;
    if (gids > 0 && gids <= 500) handleEvGids(gids);
    if (soh > 0 && soh <= 100) handleEvSOH(soh);
  } else if (id == 0x1DC && len >= 4) {
    // LB charge/discharge limits (OVMS xnl). The CHARGE limit (d[2..3],
    // /10 A) is a battery acceptance limit, not a cable signal: it stays
    // positive during regeneration while driving. It is only a weak hint
    // and is trusted for charging solely when the car is stationary and
    // pack current is negative (see tripLog.cpp).
    uint16_t limRaw = (uint16_t)(((data[2] & 0x0F) << 6) | (data[3] >> 2));
    evChargeLimitA = limRaw / 10.0f;
    evChargeLimitSeen = true;
  } else if (id == 0x5C0 && len >= 3) {
    rawTemp5c0Len = len > 8 ? 8 : len;
    memcpy(rawTemp5c0, data, rawTemp5c0Len);
    // LBC pack temperature, as used by OVMS. Valid when the multiplex bits are 01.
    if ((data[0] >> 6) == 1) {
      float temp = data[2] * 0.5f - 40.0f;
      if (temp >= -40.0f && temp <= 80.0f) handleBatteryTemp(temp);
    }
  } else if (id == 0x59E && len >= 8) {
    // ZE1 dashboard SOC: byte7 * 0.5 (OVMS patch Apr 2026, samr037).
    // Examples: 0x6E -> 55 %, 0xC8 -> 100 %, 0xAC -> 86 %
    float soc = data[7] * 0.5f;
    if (soc > 0.0f && soc <= 100.0f) {
      leafNoteZe1Frame();
      handleEvInstrumentSOC(soc);
    }
  } else if (id == 0x11A && len >= 2) {
    // CarOnOffStatus: 4-bit field at bits12-15 (intel), byte1 bits4-7.
    // The old 3-bit extraction could never produce the compared value 8,
    // so the "on" branch was dead code. Values 8=on / 4=off — verify on car.
    int status = (data[1] >> 4) & 0x0F;
    if (status == 8) handleEvVehicleOn(true);
    else if (status == 4) handleEvVehicleOn(false);
  }
}

// Direct MCP2515 register read, used only for read-only diagnostics.
static uint8_t mcpReadRegisterAt(uint8_t address, uint32_t hz) {
  SPI.beginTransaction(SPISettings(hz, MSBFIRST, SPI_MODE0));
  digitalWrite(EVCAN_SPI_CS, LOW);
  SPI.transfer(0x03);        // READ instruction
  SPI.transfer(address);
  uint8_t value = SPI.transfer(0x00);
  digitalWrite(EVCAN_SPI_CS, HIGH);
  SPI.endTransaction();
  return value;
}

static uint8_t mcpReadRegister(uint8_t address) {
  return mcpReadRegisterAt(address, 4000000);
}

// Send the MCP2515 RESET instruction and report CANSTAT. Reading CANSTAT is
// the only reliable way to tell "SPI is dead" from "chip is alive but the
// bitrate is wrong". GPIO34/35 are input-only pads without internal pulls, so
// the idle level is reported as-is (0 can mean floating or shorted to GND).
static uint8_t probeMisoPin(uint8_t pin) {
  pinMode(pin, INPUT);
  delay(2);
  uint8_t idle = digitalRead(pin);

  SPI.begin(EVCAN_SPI_SCLK, pin, EVCAN_SPI_MOSI, EVCAN_SPI_CS);
  pinMode(EVCAN_SPI_CS, OUTPUT);
  digitalWrite(EVCAN_SPI_CS, HIGH);
  delay(2);
  SPI.beginTransaction(SPISettings(1000000, MSBFIRST, SPI_MODE0));
  digitalWrite(EVCAN_SPI_CS, LOW);
  SPI.transfer(0xC0);        // RESET
  digitalWrite(EVCAN_SPI_CS, HIGH);
  SPI.endTransaction();
  delay(10);
  uint8_t canstat = mcpReadRegisterAt(0x0E, 1000000);
  Serial.printf("EV-CAN: MISO GPIO%u idle=%u CANSTAT=0x%02X\n", pin, idle, canstat);
  return canstat;
}

static void storeTiming(uint8_t idx) {
  Preferences prefs;
  if (!prefs.begin("evcan", false)) return;
  prefs.putUChar("idx", idx);
  prefs.end();
}

// Configure the controller for one candidate. Returns false when the
// MCP2515 rejects the request or the write did not reach the CNF registers.
static bool applyTiming(uint8_t idx) {
  if (!evCan) return false;
  const EvCanTiming& t = kTimings[idx];
  if (evCan->setBitrate(t.speed, t.clock) != MCP2515::ERROR_OK) return false;
  if (evCan->setListenOnlyMode() != MCP2515::ERROR_OK) return false;
  uint8_t cnf1 = mcpReadRegister(0x2A);
  uint8_t cnf2 = mcpReadRegister(0x29);
  uint8_t cnf3 = mcpReadRegister(0x28);
  lastCfgWriteOk = (cnf1 == t.cnf1 && cnf2 == t.cnf2 && cnf3 == t.cnf3);
  return true;
}

static void refreshErrorCounters() {
  lastRxError = evCan->errorCountRX();
  lastTxError = evCan->errorCountTX();
  lastErrorFlags = evCan->getErrorFlags();
}

void evCanRequestScan() {
  if (!evCanOk || scanActive) return;
  // Two fruitless sweeps in a row point at the controller itself rather than
  // the bitrate: pulse the reset line before looking again.
  if (emptySweeps >= 2) {
    emptySweeps = 0;
    evHardResets++;
    Serial.println("EV-CAN: repeated empty sweeps, hard-resetting MCP2515");
    EVCAN_RST_SET(LOW);
    delay(10);
    EVCAN_RST_SET(HIGH);
    delay(10);
    SPI.begin(EVCAN_SPI_SCLK, EVCAN_SPI_MISO, EVCAN_SPI_MOSI, EVCAN_SPI_CS);
    evCan->reset();
    uint8_t canstat = mcpReadRegister(0x0E);
    chipLooksValid = ((canstat & 0xE0) == 0x80);
  }
  timingLocked = false;
  scanActive = true;
  scanCompleted = false;
  scanStartedAt = millis();
  scanCursor = 0;
  scannedInPass = 0;
  scanPasses = 0;
  scanBestIndex = 0xFF;
  scanBestFrames = 0;
  for (uint8_t i = 0; i < kTimingCount; i++) scanResults[i] = 0;
  applyTiming(scanCursor);
  scanWindowStart = millis();
  scanWindowBaseline = canFramesA;
  Serial.println("EV-CAN: auto-detect started (clock/bitrate sweep, listen-only)");
}

static void finishScan() {
  scanActive = false;
  scanCompleted = true;
  lastScanEndMs = millis();
  if (scanBestFrames == 0) {
    emptySweeps++;
    // Do not keep a stored timing that produced nothing.
    storeTiming(0);
    activeTiming = 0;
  } else emptySweeps = 0;
  // Keep listening on the best-looking candidate, otherwise restore the
  // stored/default one so decoding resumes immediately when traffic starts.
  // A handful of phantom frames from a wrong timing is not a candidate: this
  // ZE1 EV-CAN is 16 MHz / 500 kbps, so fall back to that instead of parking
  // on garbage until the next sweep.
  if (scanBestIndex < kTimingCount && scanBestFrames >= kLockFrames) {
    activeTiming = scanBestIndex;
  } else {
    activeTiming = 0;
    storeTiming(0);
  }
  applyTiming(activeTiming);
  refreshErrorCounters();
  Serial.printf("EV-CAN: sweep finished, no timing locked (best %s / %s: %lu frames)\n",
                kTimings[activeTiming].clockName, kTimings[activeTiming].speedName,
                (unsigned long)scanBestFrames);
  Serial.print("EV-CAN: per-candidate frames:");
  for (uint8_t i = 0; i < kTimingCount; i++) {
    const EvCanTiming& t = kTimings[i];
    if (i) Serial.print(",");
    Serial.printf(" %s/%s=%u", t.clockName, t.speedName, scanResults[i]);
  }
  Serial.println();
}

static void manageScan() {
  uint32_t now = millis();
  uint32_t windowMs = (now - scanStartedAt > kScanSlowAfterMs)
                        ? kScanWindowSlowMs : kScanWindowFastMs;
  if (now - scanWindowStart < windowMs) return;

  uint32_t frames = canFramesA - scanWindowBaseline;
  scanResults[scanCursor] = frames > 255 ? 255 : (uint8_t)frames;
  if (frames > scanBestFrames) {
    scanBestFrames = frames;
    scanBestIndex = scanCursor;
  }

  if (frames >= kLockFrames) {
    timingLocked = true;
    scanActive = false;
    scanCompleted = true;
    lastScanEndMs = now;
    activeTiming = scanCursor;
    storeTiming(activeTiming);
    refreshErrorCounters();
    Serial.printf("EV-CAN: locked on %s / %s (%lu frames in %lu ms, config CRC ok=%d)\n",
                  kTimings[activeTiming].clockName, kTimings[activeTiming].speedName,
                  (unsigned long)frames, (unsigned long)windowMs,
                  lastCfgWriteOk ? 1 : 0);
    return;
  }

  scanCursor = (uint8_t)((scanCursor + 1) % kTimingCount);
  scannedInPass++;
  if (scannedInPass >= kTimingCount) {
    // One full pass over every candidate produced nothing usable.
    scannedInPass = 0;
    scanPasses++;
    if (scanPasses >= 3) {
      finishScan();
      return;
    }
  }
  applyTiming(scanCursor);
  scanWindowStart = now;
  scanWindowBaseline = canFramesA;
}

void setupEvCAN() {
  EVCAN_RST_BEGIN();
  EVCAN_RST_SET(HIGH);
  delay(10);
  EVCAN_RST_SET(LOW);
  delay(10);
  EVCAN_RST_SET(HIGH);
  delay(10);

  // Find the MISO wire instead of trusting the schematic. A common mistake is
  // SO on GPIO35 (the old draft pin) while the firmware reads GPIO34; that
  // looks exactly like a dead chip (CANSTAT=0x00). GPIO35 is also the battery
  // divider on this board, so it is reported separately.
  // На T-2CAN GPIO35 занят приёмом UART модема (SIM800 RX). pinMode() снимает
  // с пина функцию UART, и модем замолкает до перезагрузки — именно поэтому
  // AT отвечал только в первые секунды после старта.
#if BOARD_MODEM_RX != 35
  pinMode(35, INPUT);
  delay(2);
  uint8_t gpio35 = digitalRead(35);
  Serial.printf("EV-CAN: GPIO35 idle=%u (battery divider, not usable for CAN)\n", gpio35);
#endif
  uint8_t canstat = probeMisoPin(EVCAN_SPI_MISO);

  SPI.begin(EVCAN_SPI_SCLK, EVCAN_SPI_MISO, EVCAN_SPI_MOSI, EVCAN_SPI_CS);

  if (!evCan) evCan = new MCP2515(EVCAN_SPI_CS, 4000000, &SPI);
  if (!evCan) {
    Serial.println("EV-CAN: cannot allocate MCP2515 driver");
    return;
  }

  MCP2515::ERROR rst = evCan->reset();
  // Read CANSTAT even when reset() reports an error: this separates "SPI is
  // completely dead" (0x00/0xFF) from "chip answers but reset was unhappy".
  canstat = mcpReadRegister(0x0E);
  uint8_t cnf1raw = mcpReadRegister(0x2A);
  chipLooksValid = ((canstat & 0xE0) == 0x80);
  Serial.printf("EV-CAN: reset=%d CANSTAT=0x%02X CNF1=0x%02X chip_check=%s CS=%d\n",
                (int)rst, canstat, cnf1raw, chipLooksValid ? "ok" : "unexpected",
                digitalRead(EVCAN_SPI_CS));
  if (!chipLooksValid) {
    Serial.printf("EV-CAN: MCP2515 not responding (check 3V3, RST, CS%d, SCK%d, MOSI%d, MISO%d)\n",
                  EVCAN_SPI_CS, EVCAN_SPI_SCLK, EVCAN_SPI_MOSI, EVCAN_SPI_MISO);
    return;
  }
  if (rst != MCP2515::ERROR_OK) {
    Serial.println("EV-CAN: reset returned an error but CANSTAT looks valid; continuing");
  }

  // Стартовый кандидат: T-2CAN — 16 МГц (проверено на машине), T-Call — 8 МГц
  // (такие кварцы на его модулях). Дальше авто-перебор всё равно проверит
  // остальные варианты, если кадров нет.
  activeTiming = BOARD_EVCAN_START_TIMING;
  if (!applyTiming(activeTiming)) {
    Serial.println("EV-CAN: setBitrate/setListenOnlyMode failed");
    return;
  }
  evCanOk = true;
  Serial.printf("EV-CAN: MCP2515 listen-only started (Port A, %s / %s, CNF ok=%d)\n",
                kTimings[activeTiming].clockName, kTimings[activeTiming].speedName,
                lastCfgWriteOk ? 1 : 0);
}

void manageEvCAN() {
  if (!evCanOk) return;
  // checkReceive() returns bool: comparing it against ERROR_OK (0) would be
  // always false and silently discard every frame. Keep the plain bool test.
  // A wake burst can refill both MCP2515 buffers faster than the loop drains
  // them. Yield to the web server and Wi-Fi after a bounded batch instead of
  // keeping the main loop here indefinitely during heavy CAN traffic.
  uint8_t drained = 0;
  while (drained++ < 64 && evCan->checkReceive()) {
    struct can_frame frame;
    if (evCan->readMessage(&frame) != MCP2515::ERROR_OK) break;
    canFramesA++;
    // The sweep intentionally tries incorrect clock/bitrate combinations.
    // Count their frames for timing selection, but never treat them as car
    // telemetry (or reset the age of the last valid measurement). An
    // unvalidated fallback can produce plausible-looking garbage frames.
    if (scanActive || !timingLocked) continue;
    lastEvFrameMs = millis();
    evFrameSeen = true;
    canLoggerAppend('A', '<', frame.can_id, frame.data, frame.can_dlc);
    canWatchRecord('A', frame.can_id, frame.data, frame.can_dlc);
    handleEvFrame(frame.can_id, frame.can_dlc, frame.data);
  }

  // RX0OVR/RX1OVR latch until cleared; a sticky flag looks like a live fault.
  uint8_t eflg = evCan->getErrorFlags();
  if (eflg & 0xC0) evCan->clearRXnOVRFlags();

  uint32_t now = millis();
  if (now - lastErrRefreshMs >= 2000) {
    lastErrRefreshMs = now;
    refreshErrorCounters();
  }

  if (scanActive) {
    manageScan();
    return;
  }

  if (!timingLocked) {
    if (evCanLastFrameAgeSec() > 20) {
      bool dueAfterBoot = !scanCompleted && millis() > kAutoScanAfterMs;
      bool dueAgain = scanCompleted && (millis() - lastScanEndMs > kUnlockedRescanMs);
      if (dueAfterBoot || dueAgain) evCanRequestScan();
    }
  } else if (evCanLastFrameAgeSec() > kStaleLockSeconds) {
    // A wrong lock looks exactly like this: "locked" but the bus is silent
    // while the car is awake. Drop the stored timing and sweep again instead
    // of staying deaf until the next reboot.
    timingLocked = false;
    scanCompleted = false;
    Serial.printf("EV-CAN: no frames for %lu s, re-running timing sweep\n",
                  (unsigned long)kStaleLockSeconds);
    evCanRequestScan();
  }
}

bool evCanIsUp() {
  return evCanOk;
}

bool evCanChipCheckOk() {
  return chipLooksValid;
}

bool evCanConfigWritesOk() {
  return lastCfgWriteOk;
}

bool evCanIsLocked() {
  return timingLocked;
}

bool evCanScanActive() {
  return scanActive;
}

const char* evCanClockName() {
  return kTimings[scanActive ? scanCursor : activeTiming].clockName;
}

const char* evCanBitrateName() {
  return kTimings[scanActive ? scanCursor : activeTiming].speedName;
}

uint8_t evCanScanBestFrames() {
  return scanBestIndex < kTimingCount ? scanResults[scanBestIndex] : 0;
}

uint8_t evCanRxErrorCount() {
  return lastRxError;
}

uint8_t evCanTxErrorCount() {
  return lastTxError;
}

uint8_t evCanErrorFlags() {
  return lastErrorFlags;
}

uint32_t evCanHardResetCount() {
  return evHardResets;
}

uint8_t evCanRawPack(uint8_t* out) {
  if (out && rawPack1dbLen) memcpy(out, rawPack1db, 8);
  return rawPack1dbLen;
}

uint8_t evCanRawTemp(uint8_t* out) {
  if (out && rawTemp5c0Len) memcpy(out, rawTemp5c0, 8);
  return rawTemp5c0Len;
}

// Seconds since the last accepted EV-CAN frame; 0 = fresh, 0xFFFFFFFF = never.
uint32_t evCanLastFrameAgeSec() {
  if (!evFrameSeen) return 0xFFFFFFFFUL;
  return (millis() - lastEvFrameMs) / 1000UL;
}

// False when no EV-CAN frame has been decoded since boot. Without this, a
// freshly booted board treats "bus never seen" as "bus lost for 900 s" and
// closes a trip in the very tick it started.
bool evCanEverSeen() {
  return evFrameSeen;
}

// ---- скорость (0x284) ---------------------------------------------------
void handleEvSpeed(float kph) {
  if (kph < 0.0f) kph = 0.0f;
  if (kph > 250.0f) kph = 250.0f;
  evSpeed = kph;
  unsigned long now = millis();
  evSpeedMs = now ? now : 1;
}

float evSpeedKph() {
  if (!evSpeedMs) return 0.0f;
  if (millis() - evSpeedMs > 30000UL) return 0.0f;   // данные устарели
  return evSpeed;
}
