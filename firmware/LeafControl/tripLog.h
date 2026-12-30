#ifndef TRIP_LOG_H
#define TRIP_LOG_H

#include <Arduino.h>

// Trip and charge history kept on the board itself (FAT partition), so it does
// not depend on the phone being open. One JSON line per finished record.
void tripLogInit();
void tripLogTick();
// Replay persisted records incrementally. Server deduplicates by device/kind/start.
bool tripLogNextReplay(char* kind, size_t kindSize, char* line, size_t lineSize);
void tripLogReplayConfirmed();

// Закрыть открытую поездку (перед сном/перезагрузкой).
void tripLogFinishOpen(const char* reason);
// Called only from a fresh passive 0x60D READY transition. These edges are
// deliberately separate from cached vehicle state used by the UI.
void tripLogNoteReady(bool ready);

bool tripLogIsDriving();     // true while a trip is being recorded
bool tripLogIsCharging();    // true while a charge session is being recorded
// Status-facing charging flag: true only while a charge is actually measured
// (active session or fresh EV current with a plug hint). The raw CAR-CAN
// isChargingNow leaks for minutes after READY-off on this car and made
// clients record phantom charges.
bool tripLogChargeReport();

// Идёт активная сессия (поездка/климат/зарядка/машина включена) — по ней
// CanLogger пишет CAN-лог для разбора.
bool tripLogSessionActive();

// Сколько записей истории не удалось сохранить на FAT (место кончилось).
// Видно в /api/status как hist_fail: пока 0 — история пишется полностью.
uint32_t tripLogHistWriteFails();

// Отметка: запись с таким временем окончания уже ушла на сервер.
void tripLogNoteRecordSent(uint32_t endEpoch);

void tripLogSendTrips();     // stream the newest records as a JSON array
void tripLogSendCharges();
void tripLogSendClimate();
void tripLogClearTrips();
void tripLogClearCharges();
// "trips", "climate", "charges" or "all" — local files, RTC state and
// the upload queue are cleared together.
void tripLogClearKind(const char* scope);

// Day/night tariff window used when the board splits energy. Default 00:00-07:00.
void tripLogSetNightWindow(uint8_t fromHour, uint8_t toHour);
uint8_t tripLogNightFrom();
uint8_t tripLogNightTo();

// Full tariff (prices are only displayed by clients; the board stores them so
// the settings page and the app always agree).
void tripLogSetTariff(double dayPrice, double nightPrice, uint8_t fromHour, uint8_t toHour);
double tripLogTariffDay();
double tripLogTariffNight();

size_t tripLogTripsBytes();
size_t tripLogChargesBytes();
size_t tripLogTripsCount();
size_t tripLogChargesCount();

#endif
