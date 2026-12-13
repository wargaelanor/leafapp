#include "modemHw.h"
#include "modemPins.h"
#include "callAudio.h"
#include "simTraffic.h"
#include <Client.h>
#if LEAF_BOARD_TCALL
#include <Wire.h>
#endif

namespace {

HardwareSerial& simSerial = Serial2;
bool passthroughActive = false;
String savedApn;
String savedUser;
String savedPass;

void flushInput() {
  while (simSerial.available()) simSerial.read();
}

void sendCommand(const String& command) {
  flushInput();
  simSerial.print(command);
  simSerial.print("\r\n");
}

bool awaitText(const char* expected, uint32_t timeoutMs, String* response = nullptr) {
  String data;
  unsigned long started = millis();
  while (millis() - started < timeoutMs) {
    int guard = 256;
    while (simSerial.available() && guard-- > 0) {
      data += (char)simSerial.read();
      if (data.length() > 2048) data.remove(0, 1024);
      if (data.indexOf(expected) >= 0) {
        if (response) *response = data;
        return true;
      }
    }
    delay(1);
  }
  if (response) *response = data;
  return false;
}

bool commandOk(const String& command, uint32_t timeoutMs = 2000, String* response = nullptr) {
  sendCommand(command);
  String data;
  bool ok = awaitText("OK", timeoutMs, &data);
  if (command == "AT" && data.length() > 0) {
    String printable = data;
    printable.replace("\r", "<CR>");
    printable.replace("\n", "<LF>");
    Serial.printf("[modem] raw AT response: [%s]\n", printable.c_str());
  }
  if (response) *response = data;
  return ok;
}

bool fileHasSize(const String& path, size_t expected) {
  String response;
  if (!commandOk("AT+FSFLSIZE=" + path, 2500, &response)) return false;
  int marker = response.indexOf("+FSFLSIZE:");
  if (marker < 0) return false;
  return (size_t)response.substring(marker + 11).toInt() == expected;
}

bool uploadFile(const String& path, const uint8_t* data, size_t length) {
  commandOk("AT+FSDEL=" + path, 2500);
  if (!commandOk("AT+FSCREATE=" + path, 2500)) return false;
  sendCommand("AT+FSWRITE=" + path + ",0," + String(length) + ",15");
  if (!awaitText(">", 3000)) return false;
  simSerial.write(data, length);
  simSerial.flush();
  return awaitText("OK", 18000) && fileHasSize(path, length);
}

bool ensureVoiceFile(const String& path, const uint8_t* data, size_t length) {
  if (fileHasSize(path, length)) return true;
  Serial.printf("[call] uploading %s (%u bytes)\n", path.c_str(), (unsigned)length);
  bool ok = uploadFile(path, data, length);
  Serial.printf("[call] upload %s\n", ok ? "complete" : "failed");
  return ok;
}

bool escapeToAt() {
  flushInput();
  unsigned long started = millis();
  while (millis() - started < 1200) {
    while (simSerial.available()) simSerial.read();
    delay(1);
  }
  simSerial.print("+++");
  bool ok = awaitText("OK", 2000);
  passthroughActive = false;
  return ok;
}

bool parseBearerIp(const String& response, String& ip) {
  int marker = response.indexOf("+SAPBR:");
  if (marker < 0) return false;
  int firstQuote = response.indexOf('"', marker);
  int secondQuote = response.indexOf('"', firstQuote + 1);
  if (firstQuote < 0 || secondQuote <= firstQuote) return false;
  ip = response.substring(firstQuote + 1, secondQuote);
  return ip.length() > 0 && ip != "0.0.0.0";
}

int64_t daysFromCivil(int y, unsigned m, unsigned d) {
  y -= m <= 2;
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = (unsigned)(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + (int64_t)doe - 719468;
}

bool bringUpGprs(String& ip) {
  String response;
  if (commandOk("AT+SAPBR=2,1", 4000, &response) && parseBearerIp(response, ip)) return true;

  commandOk("AT+CIPSHUT", 10000);
  commandOk("AT+CIPMODE=1", 2000);
  commandOk("AT+SAPBR=3,1,\"CONTYPE\",\"GPRS\"", 2000);
  commandOk("AT+CSTT=\"" + savedApn + "\",\"" + savedUser + "\",\"" + savedPass + "\"", 2500);
  commandOk("AT+SAPBR=1,1", 45000);
  commandOk("AT+CIICR", 45000);

  for (uint8_t attempt = 0; attempt < 5; attempt++) {
    if (commandOk("AT+SAPBR=2,1", 8000, &response) && parseBearerIp(response, ip)) return true;
    delay(3000);
  }
  return false;
}

String resolveHost(const char* host) {
  IPAddress parsed;
  if (parsed.fromString(host)) return String(host);

  // The SIM800 DNS client is unreliable on some Beeline PDP sessions.
  // Keep the broker reachable without depending on CDNSGIP.
  if (String(host) == "m5.wqtt.ru") return "45.141.211.73";

  commandOk("AT+CDNSCFG=\"8.8.8.8\",\"8.8.4.4\"", 2000);
  sendCommand("AT+CDNSGIP=\"" + String(host) + "\"");
  String response;
  if (!awaitText("OK", 20000, &response)) {
    Serial.printf("[modem] DNS timeout for %s\n", host);
    return String(host);
  }
  int marker = response.indexOf("+CDNSGIP:");
  if (marker < 0) return String(host);
  int cursor = marker;
  while (true) {
    int first = response.indexOf('"', cursor);
    int second = response.indexOf('"', first + 1);
    if (first < 0 || second < 0) break;
    String token = response.substring(first + 1, second);
    IPAddress ip;
    if (ip.fromString(token)) return token;
    cursor = second + 1;
  }
  Serial.printf("[modem] DNS did not return an IP for %s\n", host);
  return String(host);
}

class Sim800Client : public Client {
 public:
  int connect(IPAddress ip, uint16_t port) override {
    String host = ip.toString();
    return connect(host.c_str(), port);
  }

  int connect(const char* host, uint16_t port) override {
    if (passthroughActive) return 1;
    if (!savedApn.length()) return 0;

    String ip;
    if (!bringUpGprs(ip)) return 0;
    // SIM800 can resolve the broker name as part of CIPSTART. A separate
    // CDNSGIP request is unreliable on some firmware revisions.
    String target = resolveHost(host);
    Serial.printf("[modem] TCP start %s:%u target=%s\n", host, port, target.c_str());
    // Clear a socket left by a previous MQTT attempt before entering
    // transparent TCP mode again. The bearer remains active.
    sendCommand("AT+CIPSHUT");
    awaitText("OK", 10000);
    commandOk("AT+CIPMODE=1", 3000);
    sendCommand("AT+CIPSTART=\"TCP\",\"" + target + "\"," + String(port));

    String line;
    String raw;
    unsigned long started = millis();
    while (millis() - started < 40000) {
      while (simSerial.available()) {
        char c = (char)simSerial.read();
        raw += c;
        if (raw.length() > 512) raw.remove(0, 256);
        if (c == '\r') continue;
        if (c == '\n') {
          line.trim();
          if (line == "CONNECT" || line == "CONNECT OK") {
            delay(150);
            flushInput();
            passthroughActive = true;
            Serial.printf("[modem] TCP passthrough %s:%u connected\n", host, port);
            return 1;
          }
          if (line == "CONNECT FAIL" || line == "ERROR" || line == "CLOSED") {
            Serial.printf("[modem] TCP connect failed: %s\n", line.c_str());
            return 0;
          }
          line = "";
        } else {
          line += c;
        }
      }
      delay(2);
    }
    raw.replace("\r", " ");
    raw.replace("\n", " ");
    Serial.printf("[modem] TCP connect timeout, last line: %s raw: [%s]\n", line.c_str(), raw.c_str());
    return 0;
  }

  size_t write(uint8_t value) override { return write(&value, 1); }
  size_t write(const uint8_t* buffer, size_t size) override {
    return passthroughActive ? simSerial.write(buffer, size) : 0;
  }
  int available() override { return passthroughActive ? simSerial.available() : 0; }
  int read() override { return available() ? simSerial.read() : -1; }
  int read(uint8_t* buffer, size_t size) override {
    return passthroughActive ? simSerial.read(buffer, size) : -1;
  }
  int peek() override { return available() ? simSerial.peek() : -1; }
  void flush() override { simSerial.flush(); }
  void stop() override {
    if (passthroughActive) escapeToAt();
    commandOk("AT+CIPSHUT", 10000);
    passthroughActive = false;
  }
  uint8_t connected() override { return passthroughActive ? 1 : 0; }
  operator bool() override { return connected(); }
};

Sim800Client tcpClient;

}

namespace modem800 {

#if LEAF_BOARD_TCALL
// T-Call v1.4 keeps the SIM800 rail alive through an IP5306 PMU. Without this
// write the boost can turn off and the modem disappears even though the UART is
// wired correctly.
static void tcallPmuKeepOn() {
  Wire.begin(BOARD_PMU_SDA, BOARD_PMU_SCL);
  Wire.beginTransmission(0x75);
  Wire.write(0x00);
  Wire.write(0x37);
  Wire.endTransmission();
}

static void tcallModemRails() {
  pinMode(BOARD_MODEM_POWER_ON, OUTPUT);
  digitalWrite(BOARD_MODEM_POWER_ON, HIGH);
  pinMode(BOARD_MODEM_RESET, OUTPUT);
  digitalWrite(BOARD_MODEM_RESET, HIGH);
  pinMode(BOARD_MODEM_DTR, OUTPUT);
  digitalWrite(BOARD_MODEM_DTR, LOW);
  pinMode(BOARD_MODEM_PWRKEY, OUTPUT);
  digitalWrite(BOARD_MODEM_PWRKEY, HIGH);
}
#endif

void hwBegin() {
#if LEAF_BOARD_TCALL
  tcallPmuKeepOn();
  tcallModemRails();
#endif
  // ESP RX <- modem TXD, ESP TX -> modem RXD.
  simSerial.begin(115200, SERIAL_8N1, MODEM_UART_RX, MODEM_UART_TX);
  delay(100);
  flushInput();
  escapeToAt();
  commandOk("ATQ0V1", 1500);
  commandOk("AT+IFC=0,0", 1500);
  commandOk("AT&D0", 1500);
  commandOk("AT+CSCLK=0", 1500);
  commandOk("ATE0", 1500);
  commandOk("AT+CMEE=1", 1000);
}

bool hwTestAt(uint32_t timeoutMs) { return commandOk("AT", timeoutMs); }

// SIM800 sleep. CSCLK=2 lets the module sleep on its own and wake when the
// host sends data or when a call/SMS arrives, so polling still works and RI
// signals an incoming call. It needs no DTR line, which this board lacks.
void hwSetSleep(bool enable) {
  commandOk(enable ? "AT+CSCLK=2" : "AT+CSCLK=0", 1500);
  Serial.printf("[call] modem sleep %s\n", enable ? "on (CSCLK=2)" : "off");
}

// ---------------------------------------------------------------- HTTP (AT+HTTP)
// SIM800 не умеет TLS с SNI, поэтому к серверу ходим по обычному HTTP на
// отдельный порт (проброс на роутере). Ответ отдаём как есть.
static bool httpInit() {
  // bringUpGprs() оставляет модуль в прозрачном режиме (CIPMODE=1) — в нём
  // AT+HTTPINIT не отвечает. Сначала просто выходим из прозрачного режима.
  commandOk("AT+CIPMODE=0", 2000);
  String r1;
  bool ok1 = commandOk("AT+HTTPINIT", 5000, &r1);
  Serial.printf("[http] init1=%d resp=%s\n", ok1, r1.length() ? r1.c_str() : "-");
  if (ok1) return true;

  // Не помогло: закрываем TCP и заново поднимаем bearer (APN уже известен).
  commandOk("AT+CIPSHUT", 8000);
  commandOk("AT+SAPBR=3,1,\"CONTYPE\",\"GPRS\"", 2000);
  String apn = savedApn.length() ? savedApn : String("internet.beeline.ru");
  commandOk("AT+SAPBR=3,1,\"APN\",\"" + apn + "\"", 2000);
  String sb;
  bool sap = commandOk("AT+SAPBR=1,1", 45000, &sb);
  Serial.printf("[http] sapbr=%d resp=%s\n", sap, sb.length() ? sb.c_str() : "-");
  commandOk("AT+HTTPTERM", 2000);
  String r2;
  bool ok2 = commandOk("AT+HTTPINIT", 5000, &r2);
  Serial.printf("[http] init2=%d resp=%s\n", ok2, r2.length() ? r2.c_str() : "-");
  return ok2;
}

static volatile bool httpBusy = false;

bool hwHttp(int method, const char* url, const char* body, String& response, int& code) {
  code = 0;
  response = "";
  // Месячный лимит трафика: полностью запрещаем HTTP через SIM, но оставляем
  // настройку включённой — после смены месяца модем заработает сам.
  if (simTrafficBlocked()) {
    static bool logged = false;
    if (!logged) {
      Serial.println("[http] SIM traffic limit reached, HTTP disabled");
      logged = true;
    }
    code = -9;
    return false;
  } else {
    static bool logged = false;
    logged = false;
  }
  // Один HTTP-запрос за раз: иначе синхронизация и ручная проверка мешают
  // друг другу на одном UART.
  if (httpBusy) { Serial.println("[http] busy"); return false; }
  httpBusy = true;
  // A bearer that lost its address still answers HTTPINIT with OK, and then
  // every HTTPACTION fails with 601 (network error). That produced a stream of
  // failed syncs while the board looked "registered". Verify the data path and
  // reopen it before spending a request.
  {
    String bearer;
    String bearerIp;
    bool up = commandOk("AT+SAPBR=2,1", 4000, &bearer) && parseBearerIp(bearer, bearerIp);
    if (!up) {
      Serial.println("[http] bearer has no address, reopening");
      commandOk("AT+SAPBR=3,1,\"CONTYPE\",\"GPRS\"", 2000);
      String apn = savedApn.length() ? savedApn : String("internet.beeline.ru");
      commandOk("AT+SAPBR=3,1,\"APN\",\"" + apn + "\"", 2000);
      commandOk("AT+SAPBR=1,1", 45000);
      for (uint8_t attempt = 0; attempt < 3 && !up; attempt++) {
        if (attempt) delay(2000);
        up = commandOk("AT+SAPBR=2,1", 8000, &bearer) && parseBearerIp(bearer, bearerIp);
      }
      if (!up) {
        Serial.println("[http] bearer still down, request skipped");
        httpBusy = false;
        return false;
      }
      Serial.printf("[http] bearer restored (%s)\n", bearerIp.c_str());
    }
  }
  if (!httpInit()) {
    httpBusy = false;
    Serial.println("[http] init failed");
    return false;
  }
  bool ok = false;

  do {
    String cidResp;
    if (!commandOk("AT+HTTPPARA=\"CID\",1", 4000, &cidResp)) {
      Serial.printf("[http] cid failed: %s\n", cidResp.c_str());
      break;
    }
    String u = String("AT+HTTPPARA=\"URL\",\"") + url + "\"";
    String urlResp;
    if (!commandOk(u, 5000, &urlResp)) {
      Serial.printf("[http] url failed: %s\n", urlResp.c_str());
      break;
    }

    if (method == 1) {
      if (!commandOk("AT+HTTPPARA=\"CONTENT\",\"application/json\"", 2000)) break;
      size_t len = body ? strlen(body) : 0;
      sendCommand("AT+HTTPDATA=" + String((unsigned long)len) + ",20000");
      String dl;
      if (!awaitText("DOWNLOAD", 6000, &dl)) { Serial.println("[http] no DOWNLOAD"); break; }
      if (len) {
        simSerial.write(reinterpret_cast<const uint8_t*>(body), len);
        simSerial.flush();
      }
      String posted;
      if (!awaitText("OK", 20000, &posted)) { Serial.println("[http] post not accepted"); break; }
    }

    sendCommand(method == 1 ? "AT+HTTPACTION=1" : "AT+HTTPACTION=0");
    String act;
    if (!awaitText("+HTTPACTION:", 45000, &act)) { Serial.println("[http] no action URC"); break; }
    // awaitText возвращается сразу по маркеру, а хвост строки
    // "+HTTPACTION: 0,200,123" приходит следующим пакетом — добираем его.
    {
      int mark = act.indexOf("+HTTPACTION:");
      unsigned long t0 = millis();
      while (millis() - t0 < 1500) {
        while (simSerial.available()) act += (char)simSerial.read();
        int nl = act.indexOf('\n', mark);
        if (nl > 0) break;
        delay(5);
      }
    }
    Serial.printf("[http] action raw: %s\n", act.substring(act.indexOf("+HTTPACTION:")).c_str());
    int p = act.indexOf("+HTTPACTION:");
    int p2 = act.indexOf(',', p);
    int p3 = act.indexOf(',', p2 + 1);
    if (p2 < 0 || p3 < 0) break;
    code = act.substring(p2 + 1, p3).toInt();
    long declared = act.substring(p3 + 1).toInt();

    sendCommand("AT+HTTPREAD");
    String rd;
    if (!awaitText("+HTTPREAD:", 10000, &rd)) { Serial.println("[http] no read"); break; }
    {
      int mark = rd.indexOf("+HTTPREAD:");
      unsigned long t0 = millis();
      while (millis() - t0 < 1000) {
        while (simSerial.available()) rd += (char)simSerial.read();
        int nl0 = rd.indexOf('\n', mark);
        if (nl0 > 0) break;
        delay(5);
      }
    }
    int nl = rd.indexOf('\n', rd.indexOf("+HTTPREAD:"));
    if (nl < 0) break;
    String head = rd.substring(nl + 1);
    String tail;
    awaitText("OK", 10000, &tail);
    String all = head + tail;
    int okPos = all.lastIndexOf("OK");
    if (okPos >= 0) all = all.substring(0, okPos);
    all.trim();
    response = all;
    // Учитываем реальные байты HTTP: URL и тело запроса плюс размер ответа,
    // который сообщил SIM800 в +HTTPACTION. 512 Б — оценка заголовков.
    size_t respBytes = declared > 0 ? (size_t)declared : response.length();
    size_t reqBytes = url ? strlen(url) : 0;
    if (method == 1 && body) reqBytes += strlen(body);
    simTrafficAdd((uint32_t)(reqBytes + respBytes + 512U));
    ok = (code >= 200 && code < 400);
  } while (false);

  commandOk("AT+HTTPTERM", 3000);
  httpBusy = false;
  return ok;
}

bool hwSimReady() {
  String response;
  return commandOk("AT+CPIN?", 3000, &response) && response.indexOf("READY") >= 0;
}

bool hwSelectNetwork(const char* apn, const char* user) {
  String apnValue = apn ? apn : "";
  String userValue = user ? user : "";
  apnValue.toLowerCase();
  userValue.toLowerCase();
  if (apnValue.indexOf("beeline") >= 0 || userValue == "beeline") {
    Serial.println("[modem] selecting Beeline (25099)");
    // Only force Beeline if not already registered on a 250-xxx MCC.
    String cops;
    if (commandOk("AT+COPS?", 3000, &cops) &&
        cops.indexOf("+COPS:") >= 0 && cops.indexOf("\"250") >= 0) {
      return true; // already on a Russian operator - skip forced attach
    }
    return commandOk("AT+COPS=1,2,\"25099\"", 180000);
  }
  commandOk("AT+COPS=0", 10000);
  return true;
}

bool hwNetworkConnected() {
  String response;
  if (!commandOk("AT+CREG?", 3000, &response)) return false;
  return response.indexOf(",1") >= 0 || response.indexOf(",5") >= 0;
}

// Числовой статус регистрации (вторая цифра CREG) или -1, если модем не
// отвечает. -1 вместе с неудачным CSQ = модем умер (просадка питания).
int hwRegState() {
  String response;
  if (!commandOk("AT+CREG?", 3000, &response)) return -1;
  int marker = response.indexOf("+CREG:");
  if (marker < 0) return -1;
  int comma = response.indexOf(',', marker);
  if (comma < 0) return -1;
  return response.substring(comma + 1).toInt();
}

// SIM800 reports network time as "yy/MM/dd,hh:mm:ss+zz" (zz is a quarter-hour
// offset from UTC). Use it to set the board clock when NTP is unavailable.
bool hwNetworkTime(uint32_t* epoch) {
  String response;
  if (!commandOk("AT+CCLK?", 3000, &response)) return false;
  int marker = response.indexOf("+CCLK:");
  if (marker < 0) return false;
  int firstQuote = response.indexOf('"', marker);
  int secondQuote = response.indexOf('"', firstQuote + 1);
  if (firstQuote < 0 || secondQuote <= firstQuote) return false;
  String stamp = response.substring(firstQuote + 1, secondQuote);
  if (stamp.length() < 17) return false;

  int year = 2000 + stamp.substring(0, 2).toInt();
  unsigned month = (unsigned)stamp.substring(3, 5).toInt();
  unsigned day = (unsigned)stamp.substring(6, 8).toInt();
  int hour = stamp.substring(9, 11).toInt();
  int minute = stamp.substring(12, 14).toInt();
  int second = stamp.substring(15, 17).toInt();
  int tzQuarter = 0;
  int plus = stamp.indexOf('+', 17);
  int minus = stamp.indexOf('-', 17);
  if (plus > 0) tzQuarter = stamp.substring(plus + 1).toInt();
  else if (minus > 0) tzQuarter = -stamp.substring(minus + 1).toInt();

  if (year < 2020 || month < 1 || month > 12 || day < 1 || day > 31) return false;
  int64_t value = daysFromCivil(year, month, day) * 86400 +
                  (int64_t)hour * 3600 + (int64_t)minute * 60 + second -
                  (int64_t)tzQuarter * 900;
  if (value < 1600000000) return false;
  if (epoch) *epoch = (uint32_t)value;
  return true;
}

int16_t hwSignal() {
  String response;
  if (!commandOk("AT+CSQ", 2000, &response)) return -1;
  int marker = response.indexOf("+CSQ:");
  if (marker < 0) return -1;
  int comma = response.indexOf(',', marker);
  return response.substring(marker + 5, comma).toInt();
}

bool hwGprsConnect(const char* apn, const char* user, const char* pass) {
  savedApn = apn ? apn : "";
  savedUser = user ? user : "";
  savedPass = pass ? pass : "";
  String ip;
  bool ok = bringUpGprs(ip);
  Serial.printf("[modem] GPRS %s%s%s\n", ok ? "IP " : "failed", ok ? ip.c_str() : "", ok ? "" : "");
  return ok;
}

bool hwGprsDisconnect() {
  tcpClient.stop();
  // Do NOT clear savedApn/user/pass: they are needed for a fast reattach
  // after Wi-Fi drops. Clearing forces a full CSTT+SAPBR+CIICR (~45 s)
  // every time the modem switches between Wi-Fi and cellular.
  return true;
}

Client* hwTcpClient() { return &tcpClient; }

bool hwPrepareVoiceCalls() {
  if (passthroughActive) tcpClient.stop();
  bool clip = commandOk("AT+CLIP=1", 2000);
  String response;
  bool dtam = commandOk("AT+DTAM=?", 2000, &response) && response.indexOf("+DTAM:") >= 0;
  bool crec = commandOk("AT+CREC=?", 2000, &response) && response.indexOf("+CREC:") >= 0;
  bool files = false;
  if (clip && dtam && crec) {
    commandOk("AT+FSHEX=0", 1500);
    commandOk("AT+CREC=9,0", 3000); // Ensure C:\User record directory exists.
    files = ensureVoiceFile("C:\\User\\climate_on.amr", CLIMATE_ON_AMR, CLIMATE_ON_AMR_LEN) &&
            ensureVoiceFile("C:\\User\\climate_off.amr", CLIMATE_OFF_AMR, CLIMATE_OFF_AMR_LEN);
  }
  Serial.printf("[call] SIM800 voice support CLIP=%d DTAM=%d CREC=%d files=%d\n",
                clip, dtam, crec, files);
  return clip && dtam && crec && files;
}

bool hwIncomingCaller(String* number, uint32_t timeoutMs) {
  if (passthroughActive) tcpClient.stop();
  unsigned long started = millis();
  // A short timeout means "one quick look": the caller polls this from the main
  // loop, and retrying inside that loop for 700 ms starved the web server.
  const bool single = timeoutMs <= 200;
  while (millis() - started < timeoutMs) {
    String response;
    uint32_t remaining = timeoutMs - (millis() - started);
    uint32_t commandTimeout = remaining < 600 ? remaining : 600;
    if (commandOk("AT+CLCC", commandTimeout, &response)) {
      int marker = response.indexOf("+CLCC:");
      int firstComma = response.indexOf(',', marker);
      int secondComma = response.indexOf(',', firstComma + 1);
      int thirdComma = response.indexOf(',', secondComma + 1);
      int firstQuote = response.indexOf('"', marker);
      int secondQuote = response.indexOf('"', firstQuote + 1);
      int state = secondComma > firstComma ? response.substring(secondComma + 1, thirdComma).toInt() : -1;
      if (marker >= 0 && state == 4 && firstQuote > marker && secondQuote > firstQuote) {
        if (number) *number = response.substring(firstQuote + 1, secondQuote);
        return true;
      }
    }
    if (single) break;
    delay(100);
  }
  return false;
}

void hwRejectCall() {
  commandOk("ATH", 3000);
}

bool hwAnswerAndPlay(uint8_t recordId) {
  String path = recordId == 1 ? "C:\\User\\climate_on.amr" : "C:\\User\\climate_off.amr";
  size_t expected = recordId == 1 ? CLIMATE_ON_AMR_LEN : CLIMATE_OFF_AMR_LEN;
  String response;
  if (!fileHasSize(path, expected)) {
    Serial.printf("[call] voice file %s is missing\n", path.c_str());
    hwRejectCall();
    return false;
  }
  if (!commandOk("ATA", 5000)) {
    String caller;
    if (!hwIncomingCaller(&caller, 1200) || !commandOk("ATA", 5000)) {
      Serial.println("[call] ATA failed");
      hwRejectCall();
      return false;
    }
  }
  delay(500);
  if (!commandOk("AT+DTAM=1", 2000)) {
    Serial.println("[call] remote audio mode unsupported");
    hwRejectCall();
    return false;
  }
  if (!commandOk("AT+CREC=4,\"" + path + "\",0,80,0", 3000)) {
    Serial.println("[call] voice playback failed");
    hwRejectCall();
    return false;
  }

  // Wait for the recording to finish, with a hard cap so a corrupt slot
  // cannot hold the call indefinitely.
  unsigned long started = millis();
  delay(500);
  while (millis() - started < 12000) {
    if (commandOk("AT+CREC?", 2000, &response) && response.indexOf("+CREC: 0") >= 0) break;
    delay(300);
  }
  hwRejectCall();
  return true;
}

bool hwEnableGps() { return false; }
bool hwGetGps(float*, float*, float*, float*) { return false; }

void hwPulsePwrKey(int pin, bool powerOn) {
  if (pin <= 0) return;
  pinMode(pin, OUTPUT);
  digitalWrite(pin, LOW);
  delay(powerOn ? 1200 : 1800);
  digitalWrite(pin, HIGH);
}

}
