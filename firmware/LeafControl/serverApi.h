#ifndef SERVER_API_H
#define SERVER_API_H

#include <Arduino.h>

// Связь платы с собственным сервером LeafControl (замена MQTT/OVMS).
//
// Первый запуск: плата генерирует свой логин и пароль, печатает их в serial
// и регистрируется на сервере (POST /api/device/enroll). На сервере устройство
// появляется в статусе pending, админ одобряет его в веб-интерфейсе.
//
// Дальше плата раз в несколько секунд отправляет состояние, раз в 3 секунды
// опрашивает очередь команд и подтверждает выполнение.

// Точка телеметрии для графиков: плата копит их сама и отправляет пачкой.
void serverApiHistSample(float soc, float kw, float batt, float spd);

void serverApiBegin();
void serverApiTick();
// Диагностика живости Wi-Fi: возраст последнего успешного ответа сервера.
unsigned long serverWifiIdleMs();
void serverNoteWifiAlive();

// Вызывается из loop(): выполняет команду с сервера в основном цикле.
void serverApiCommandPump();

// true, если включена связь с сервером и есть Wi-Fi
bool serverApiReady();

// millis() последнего успешного обмена с сервером; 0 — обмена ещё не было.
unsigned long serverApiLastOkMs();
// Транспорт последнего запроса: 1 — TLS, 0 — обычный HTTP, -1 — ещё не было.
int serverApiLastTls();

// Логин/пароль, которые плата выдала при первом запуске (для показа в UI).
const char* serverApiLogin();
const char* serverApiPassword();
const char* serverApiStatusText();
const char* serverApiBase();
const char* serverApiClaimCode();

// Сменить адрес сервера (serial CLI "set base"). Сохраняется в NVS.
void serverApiSetBase(const char* base);

// Домашний plain-адрес сервера: пустая строка выключает обход TLS.
void serverApiSetLan(const char* lan);
const char* serverApiLanBase();
bool serverApiLanActive();

// Обновить прошивку с сервера прямо сейчас (net-профиль, кнопка на странице).
// Блокирует вызывающий контекст до перезагрузки платы; true — скачивание
// началось.
bool serverApiFirmwareUpdateNow();

// Обработчик команд с сервера. Реализуется в скетче.
typedef void (*ServerCommandHandler)(const char* name, const char* argsJson);
// Применить одну настройку в формате {"key":"...","value":...}.
void serverApiApplyConfig(const char* argsJson);

void serverApiSetCommandHandler(ServerCommandHandler handler);

// Запись завершённой поездки/зарядки ("trip"/"charge", JSON-строка платы).
// Вызывается из tripLog; ставит запись в очередь отправки.
void serverApiOnRecord(const char* kind, const char* line);
// Drop not-yet-uploaded records after a history clear ("trips"/"charges"/"all").
void serverApiClearRecords(const char* scope);
// Tell the server that the board cleared its own history, so phones follow.
void serverApiNotifyHistoryClear(const char* scope);

#endif
