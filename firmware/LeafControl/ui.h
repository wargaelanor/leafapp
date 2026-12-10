#include "tripLog.h"
#ifndef UI_H
#define UI_H

#include <Arduino.h>
#include <WebServer.h>
#include "vehicleTypes.h"
#include "configuration.h"
#include "simTraffic.h"

// Escape a string for use inside an HTML attribute value
static String htmlEscapeAttr(const char* s) {
  String out;
  for (const char* p = s; *p; p++) {
    switch (*p) {
      case '&': out += F("&amp;"); break;
      case '<': out += F("&lt;"); break;
      case '>': out += F("&gt;"); break;
      case '"': out += F("&quot;"); break;
      case '\'': out += F("&#39;"); break;
      default: out += *p; break;
    }
  }
  return out;
}

// sendContent("") terminates the chunked stream, so never send an empty String mid-page
static void sendNonEmpty(WebServer& server, const String& value) {
  if (value.length() > 0) {
    server.sendContent(value);
  }
}

// Board settings page — NissanConnect style
void sendSettingsPage(WebServer& server, const char* saveResult) {
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.sendHeader("Cache-Control", "no-store, no-cache, must-revalidate");
  server.send(200, "text/html", "");

  server.sendContent(F(
    "<!DOCTYPE html><html lang='ru'><head><meta charset='UTF-8'>"
    "<meta name='viewport' content='width=device-width, initial-scale=1, viewport-fit=cover'>"
    "<meta name='theme-color' content='#0077ac'><title>Настройки — Leaf Control</title>"
    "<style>\n"
    "*{margin:0;padding:0;box-sizing:border-box;-webkit-tap-highlight-color:transparent}\n"
    "html,body{height:100%;overflow:hidden;overscroll-behavior-y:none}\n"
    "body{background:#f4f5f7;font-family:-apple-system,BlinkMacSystemFont,'Segoe UI',Roboto,Arial,sans-serif;color:#333;display:flex;justify-content:center}\n"
    ".app{width:100%;max-width:480px;height:100vh;height:100dvh;overflow:hidden;background:#f4f5f7;display:flex;flex-direction:column}\n"
    ".appbar{height:48px;background:#f9f9f9;display:flex;align-items:center;padding:0 16px;flex-shrink:0;border-bottom:1px solid #f1f1f1}\n"
    ".appbar .brand{display:flex;align-items:center;gap:8px}\n"
    ".appbar .brand svg{width:28px;height:12px}\n"
    ".appbar .brand span{font-size:15px;color:#333;letter-spacing:.5px}\n"
    ".screens{flex:1;overflow-y:auto;padding-bottom:24px;overscroll-behavior-y:contain;-webkit-overflow-scrolling:touch;touch-action:pan-y}\n"
    ".settings-list{margin:8px 16px;background:#fff;border-radius:8px;box-shadow:0 1px 3px rgba(0,0,0,.06);overflow:hidden}\n"
    ".section{background:#fff;border-bottom:1px solid #eceef1}\n"
    ".section:last-child{border-bottom:0}\n"
    ".section summary{list-style:none;min-height:54px;padding:0 16px;display:flex;align-items:center;justify-content:space-between;gap:12px;font-size:15px;font-weight:500;color:#333;cursor:pointer;user-select:none}\n"
    ".section summary::-webkit-details-marker{display:none}\n"
    ".section summary:after{content:'›';font-size:25px;font-weight:300;color:#8e8e93;line-height:1;transform:rotate(0);transition:transform .18s}\n"
    ".section[open] summary:after{transform:rotate(90deg)}\n"
    ".section[open] summary{color:#0077ac;border-bottom:1px solid #f0f1f3}\n"
    ".section-body{padding:2px 16px 16px}\n"
    ".remote-options{margin:8px -16px 0}\n"
    ".remote-choice{display:flex;align-items:center;gap:11px;min-height:48px;margin:0;padding:0 16px;border-bottom:1px solid #f0f1f3;font-size:15px;color:#333;cursor:pointer}\n"
    ".remote-choice input{width:19px;height:19px;accent-color:#0077ac;flex:0 0 auto}\n"
    ".remote-panel{padding:4px 0 2px}\n"
    ".remote-panel[hidden]{display:none}\n"
    ".remote-panel-title{font-size:13px;font-weight:600;color:#0077ac;margin:16px 0 2px}\n"
    ".accent-line{width:26px;height:1px;background:#40a0da;margin-bottom:8px}\n"
    ".status-line{display:flex;align-items:center;gap:8px;font-size:13px;color:#707070;margin-bottom:4px}\n"
    ".status-line i{width:8px;height:8px;border-radius:50%;display:block}\n"
    ".status-line .on{background:#34c759}\n"
    ".status-line .off{background:#ff3b30}\n"
    ".status-line .none{background:#c1c1c1}\n"
    "label{display:block;font-size:12px;color:#707070;margin:14px 0 5px}\n"
    "input[type=text],input[type=password],input[type=number],select{width:100%;padding:11px;font-size:15px;font-family:inherit;border:1px solid #e3e3e3;border-radius:6px;background:#f9f9f9}\n"
    "input:focus{outline:none;border-color:#0077ac;background:#fff}\n"
    "input::placeholder{color:#e67e22;opacity:1;font-style:italic}\n"
    ".broker-link{display:inline-block;margin-top:12px;color:#0077ac;font-size:13px;text-decoration:none}\n"
    ".hint{font-size:12px;color:#707070;margin-top:10px}\n"
    ".chk{display:flex;align-items:center;gap:8px;margin-top:14px;font-size:14px;color:#333;cursor:pointer}\n"
    ".chk input{width:18px;height:18px;accent-color:#0077ac}\n"
    ".btn{display:block;width:100%;padding:13px;border:none;border-radius:6px;font-size:14px;font-family:inherit;cursor:pointer;letter-spacing:.3px;margin-top:18px}\n"
    ".btn-save{background:#0077ac;color:#fff}\n"
    ".btn-save:active{background:#005f8c}\n"
    ".btn-back{background:#fff;color:#0077ac;box-shadow:0 1px 3px rgba(0,0,0,.06);text-decoration:none;text-align:center}\n"
    ".wifi-list{display:flex;flex-direction:column;gap:6px;margin-top:10px}\n"
    ".net-list{display:flex;flex-direction:column;gap:6px;margin:10px 0 4px}\n"
    ".net-row{display:flex;align-items:center;gap:10px;padding:10px 12px;border:1px solid #e5e7eb;border-radius:8px;background:#fff}\n"
    ".net-row.active{border-color:#0077ac;background:#eef7fc}\n"
    ".net-main{flex:1;min-width:0}\n"
    ".net-name{font-size:14px;font-weight:600;overflow-wrap:anywhere}\n"
    ".net-meta{font-size:12px;color:#707070;margin-top:2px;overflow-wrap:anywhere}\n"
    ".net-tag{font-size:11px;color:#1a7f37;font-weight:600}\n"
    ".net-act{flex:0 0 auto;border:1px solid #e5e7eb;background:#fff;color:#0077ac;border-radius:6px;padding:8px 10px;font-size:12px;font-family:inherit;cursor:pointer}\n"
    ".net-del{flex:0 0 auto;border:1px solid #e5e7eb;background:#fff;color:#d93025;border-radius:6px;padding:8px 10px;font-size:12px;font-family:inherit;cursor:pointer}\n"
    ".net-form{margin-top:12px;padding:12px;border:1px solid #e5e7eb;border-radius:8px;background:#fafbfc}\n"
    ".net-ssid-row{display:flex;gap:8px;align-items:stretch}\n"
    ".net-ssid-row input{flex:1;min-width:0}\n"
    ".net-ssid-row button{flex:0 0 auto;width:auto;padding:0 12px;font-size:13px;border:1px solid #0077ac;background:#fff;color:#0077ac;border-radius:6px;font-family:inherit;cursor:pointer}\n"
    ".btn-add{background:#fff;color:#0077ac;border:1px dashed #9ecbe4}\n"
    ".dark .net-row{background:#161a1f;border-color:#3a424d}\n"
    ".dark .net-row.active{border-color:#4da3ff;background:#122334}\n"
    ".dark .net-form{background:#1c2128;border-color:#3a424d}\n"
    ".dark .net-ssid-row button,.dark .btn-add,.dark .net-act{background:#161a1f;border-color:#4da3ff;color:#4da3ff}\n"
    ".dark .net-del{background:#161a1f;border-color:#3a424d;color:#ff6b60}\n"
    ".wifi-list button{text-align:left;padding:10px 12px;border:1px solid #e5e7eb;border-radius:6px;background:#fff;font-family:inherit;font-size:13px;color:#333;cursor:pointer}\n"
    ".wifi-list button:active{background:#eef7fc}\n"
    ".dark .wifi-list button{background:#161a1f;border-color:#3a424d;color:#e6edf3}\n"
    ".saved-banner{background:#e8f7ee;color:#1a7f37;text-align:center;font-size:13px;padding:10px;border-radius:8px;margin:8px 16px}\n"
    ".net-status{margin:8px 16px;padding:10px 12px;background:#eef4fa;border-radius:8px;font-size:12px;color:#456;line-height:1.5}\n"
    "/* Dark theme: follows the phone, or ?theme=dark for testing. */\n"
    ".dark{color-scheme:dark}\n"
    ".dark body,.dark .app{background:#181c21;color:#e6edf3}\n"
    ".dark .appbar{background:#20252c;border-bottom-color:#2d333b}\n"
    ".dark .appbar .brand span{color:#e6edf3}\n"
    ".dark .appbar svg circle,.dark .appbar svg path{stroke:#e6edf3}\n"
    ".dark .settings-list,.dark .section{background:#20252c}\n"
    ".dark .section{border-bottom-color:#2d333b}\n"
    ".dark .section summary{color:#e6edf3}\n"
    ".dark .section[open] summary{color:#4da3ff;border-bottom-color:#2d333b}\n"
    ".dark .section summary:after{color:#8b949e}\n"
    ".dark .remote-choice{color:#e6edf3;border-bottom-color:#2d333b}\n"
    ".dark .remote-panel-title,.dark .broker-link{color:#4da3ff}\n"
    ".dark .accent-line{background:#4da3ff}\n"
    ".dark .status-line,.dark label,.dark .hint{color:#8b949e}\n"
    ".dark input[type=text],.dark input[type=password],.dark input[type=number],.dark select{background:#161a1f;border-color:#3a424d;color:#e6edf3}\n"
    ".dark input:focus{background:#1c2128;border-color:#4da3ff}\n"
    ".dark input::placeholder{color:#d29922}\n"
    ".dark .chk{color:#e6edf3}\n"
    ".dark .btn-back{background:#20252c;color:#4da3ff;box-shadow:none}\n"
    ".dark .saved-banner{background:#12351f;color:#6ee7a0}\n"
    ".dark .net-status{background:#20252c;color:#8b949e}\n"
    "</style>"
    "<script>(function(){var m=location.search.match(/[?&]theme=(dark|light)\\b/);"
    "var d=m?m[1]==='dark':window.matchMedia('(prefers-color-scheme: dark)').matches;"
    "if(d)document.documentElement.className+=' dark';})();</script>"
    "</head><body><div class='app'>"
    "<div class='appbar'><div class='brand'>"
    "<svg viewBox='0 0 60 24' fill='none'><circle cx='30' cy='12' r='10.5' stroke='#333' stroke-width='1.5'/><path d='M14 12h9m14 0h9' stroke='#333' stroke-width='1.5'/><path d='M20 8.5l-3 3.5 3 3.5M40 8.5l3 3.5-3 3.5' stroke='#333' stroke-width='1.2' fill='none'/></svg>"
    "<span>Leaf Control</span></div></div>"
    "<div class='screens'>\n"
  ));

  // Live network state: the settings page is also the recovery screen when the
  // board cannot join the house Wi-Fi, so show what it is doing right now.
  server.sendContent(F("<div class='net-status'>"));
  if (WiFi.status() == WL_CONNECTED) {
    server.sendContent(F("Wi-Fi: "));
    server.sendContent(WiFi.SSID());
    server.sendContent(F(" · "));
    server.sendContent(WiFi.localIP().toString());
    server.sendContent(F(" · "));
    server.sendContent(String(WiFi.RSSI()));
    server.sendContent(F(" dBm"));
    // The name (leaf.local) only resolves where mDNS works - Android browsers
    // do not, which made the board look unreachable. The IP always works on the
    // same Wi-Fi, so it is shown first and in full.
    server.sendContent(F("<br>Страница платы: <b>http://"));
    server.sendContent(WiFi.localIP().toString());
    server.sendContent(F("</b> — открывается с телефона в этой же Wi-Fi"));
  } else {
    server.sendContent(F("Wi-Fi: нет подключения к сохранённой сети"));
  }
  server.sendContent(F("<br>Точка доступа: "));
  server.sendContent(WiFi.softAPIP().toString());
  server.sendContent(F("</div>\n"));

  if (saveResult != nullptr) {
    server.sendContent(F("<div class='saved-banner'>"));
    server.sendContent(saveResult);
    server.sendContent(F("</div>\n"));
  }

  server.sendContent(F("<form action='/settings_save' method='POST'><div class='settings-list'>\n"));
  server.sendContent(F("<details class='section' data-section='remote'><summary>Удалённое подключение</summary><div class='section-body'>\n"
    "<div class='remote-options'>"));
  RemoteTransport remoteMode = getRemoteTransport();
  server.sendContent(F("<label class='remote-choice'><input type='radio' name='remote_mode' value='0'"));
  if (remoteMode == RemoteTransport::LOCAL) server.sendContent(F(" checked"));
  server.sendContent(F("><span>Без подключения — полный интерфейс</span></label>\n"
    "<label class='remote-choice'><input type='radio' name='remote_mode' value='1'"));
  if (remoteMode == RemoteTransport::SERVER) server.sendContent(F(" checked"));
  server.sendContent(F("><span>Сервер — лёгкий интерфейс и постоянная связь</span></label>\n"));
  server.sendContent(F(
    "<div class='remote-panel' data-remote-panel='all'>\n"
    "<div class='remote-panel-title'>Только звонок</div>\n"
    "<div class='hint'>Управление идёт только голосовым звонком с разрешённого номера: климат включается и выключается по звонку, приложение и интернет-сервисы не используются. "
    "Модем между звонками спит и просыпается сам при входящем вызове, поэтому расход энергии минимальный. "
    "Wi-Fi при этом остаётся включённым: страница платы и интернет через вашу сеть работают как обычно.</div>\n"
    "<div class='hint'>Разрешённые номера задаются в разделе «Модем и звонки». Без номера в списке звонок будет отклонён.</div>\n"
    "</div>\n"
    "<button type='submit' class='btn btn-save'>Сохранить</button>\n"
    "</div></details>\n"
    "<details class='section' data-section='wifi'><summary>Wi-Fi</summary><div class='section-body'>\n"
    "<div class='remote-panel-title'>Своя точка доступа платы</div>\n"
    "<label for='ap_ssid'>Название сети (пусто — точка доступа выключена)</label>\n"
    "<input type='text' id='ap_ssid' name='ap_ssid' value='"
  ));
  sendNonEmpty(server, htmlEscapeAttr(getApSSID()));
  server.sendContent(F(
    "' placeholder='LeafControl-AP' autocapitalize='off' autocorrect='off' spellcheck='false' autocomplete='off'>\n"
    "<label for='ap_password'>Пароль (мин. 8 символов, пусто — не менять)</label>\n"
    "<input type='password' id='ap_password' name='ap_password' value='' placeholder='••••••••' autocapitalize='off' autocorrect='off' spellcheck='false' autocomplete='new-password' lang='en'>\n"
    "<div class='hint'>Плата раздаёт эту сеть, когда не может подключиться к вашей: так всегда есть зайти в настройки с телефона. Когда домашний Wi-Fi работает, точка доступа живёт на том же канале, что и роутер.</div>\n"
    "<div class='remote-panel-title'>Имя платы в сети</div>\n"
    "<label for='host_name'>По этому имени телефон находит плату</label>\n"
    "<input type='text' id='host_name' name='host_name' value='"
  ));
  sendNonEmpty(server, htmlEscapeAttr(getHostName()));
  server.sendContent(F(
    "' placeholder='leaf' autocapitalize='off' autocorrect='off' spellcheck='false' autocomplete='off'>\n"
    "<div class='hint'>Короткое имя для сетей, где работает mDNS (iPhone, Mac, Windows): <b>http://"
  ));
  sendNonEmpty(server, htmlEscapeAttr(getHostName()));
  server.sendContent(F(
    ".local</b>. В Android-браузере имя не открывается — там используйте адрес из строки состояния выше. Латиница, цифры и дефис; после смены имя обновляется само, без перезагрузки.</div>\n"
    "<button type='submit' class='btn btn-save'>Сохранить</button>\n"
    "<div class='remote-panel-title'>Сети, к которым подключаться</div>\n"
    "<div class='hint'>Плата перебирает их по порядку и держится за текущую, пока она доступна. Пароли не показываются, пустое поле пароля означает «не менять».</div>\n"
    "<div id='wifi_nets' class='net-list'></div>\n"
    "<div id='wifi_nets_note' class='hint'></div>\n"
    "<button type='button' class='btn btn-add' id='net-add-btn'>Добавить сеть</button>\n"
    "<div id='net-form' class='net-form' hidden>\n"
    "<label for='net_name'>Название для списка</label>\n"
    "<input type='text' id='net_name' placeholder='Дом' autocapitalize='off' autocomplete='off'>\n"
    "<label for='net_ssid'>Название сети Wi-Fi (SSID)</label>\n"
    "<div class='net-ssid-row'>\n"
    "<input type='text' id='net_ssid' placeholder='Например spec_tech' autocapitalize='off' autocorrect='off' spellcheck='false' autocomplete='off'>\n"
    "<button type='button' id='net-scan-btn'>Найти сети</button>\n"
    "</div>\n"
    "<div id='net_scan_list' class='wifi-list' hidden></div>\n"
    "<label for='net_pass'>Пароль сети</label>\n"
    "<input type='password' id='net_pass' placeholder='' autocapitalize='off' autocorrect='off' spellcheck='false' autocomplete='new-password' lang='en'>\n"
    "<button type='button' class='btn btn-save' id='net-save-btn'>Сохранить сеть</button>\n"
    "<button type='button' class='btn btn-back' id='net-cancel-btn'>Отмена</button>\n"
    "<div id='net_form_note' class='hint'></div>\n"
    "</div>\n"
    "</div></details>\n"
    "<details class='section' data-section='security'><summary>Безопасность</summary><div class='section-body'>\n"
    "<label class='chk' style='margin-top:0'><input type='checkbox' name='locking_enabled' value='1'"
  ));
  if (getLockingEnabled()) server.sendContent(F(" checked"));
  server.sendContent(F(
    "> Разрешить удалённую блокировку/разблокировку</label>\n"
    "<div class='hint'>Команды lock/unlock работают только при включённом пункте. Не включайте, если в салоне могут оставаться дети или животные: плата сможет закрыть двери дистанционно.</div>\n"
    "<button type='submit' class='btn btn-save'>Сохранить</button>\n"
    "</div></details>\n"
    "<details class='section' data-section='modem'><summary>Мобильный модем</summary><div class='section-body'>\n"
    "<label class='chk' style='margin-top:0'><input type='checkbox' id='modem_enable' name='modem_enable' value='1'"
  ));
  if (getModemEnable()) server.sendContent(F(" checked"));
  server.sendContent(F(
     ">Сотовый модем (резервный интернет и звонки)</label>\n"
    "<div class='hint'>Тип модема (SIM800 или A7670) выбирается ниже, в «Дополнительных настройках». Поля ниже — для SIM800.</div>\n"
    "<div id='m800box'>\n"
    "<label for='modem800_apn_preset'>Готовый APN оператора</label>\n"
    "<select id='modem800_apn_preset'>"
    "<option value=''>— выбрать —</option>"
    "<option value='mts'>МТС</option>"
    "<option value='beeline'>Билайн</option>"
    "<option value='megafon'>МегаФон</option>"
    "<option value='tele2'>Tele2</option>"
    "</select>\n"
    "<input type='hidden' id='modem800_preset' name='modem800_preset' value=''>\n"
    "<div class='hint'>Выбор заполнит APN, логин и пароль ниже; поля остаются редактируемыми.</div>\n"
    "<label for='modem800_apn'>APN (SIM800)</label>\n"
    "<input type='text' id='modem800_apn' name='modem800_apn' value='"
  ));
  sendNonEmpty(server, htmlEscapeAttr(getModem800Apn()));
  server.sendContent(F(
    "' placeholder='internet' autocapitalize='off' autocorrect='off' spellcheck='false' autocomplete='off'>\n"
     "<label for='modem800_user'>APN пользователь (пусто — не менять)</label>\n"
     "<input type='text' id='modem800_user' name='modem800_user' value='"
   ));
   sendNonEmpty(server, htmlEscapeAttr(getModem800User()));
   server.sendContent(F(
     "' autocapitalize='off' autocorrect='off' spellcheck='false' autocomplete='off'>\n"
     "<label for='modem800_pass'>APN пароль (пусто — не менять)</label>\n"
     "<input type='password' id='modem800_pass' name='modem800_pass' value='' placeholder='"
   ));
    server.sendContent(strlen(getModem800Pass()) > 0 ? "сохранён — пусто не менять" : "не задан");
    server.sendContent(F("'>\n"
     "<script>(function(){"
     "var p={mts:['internet.mts.ru','mts','mts'],"
     "beeline:['internet.beeline.ru','beeline','beeline'],"
     "megafon:['internet','gdata','gdata'],"
     "tele2:['internet.tele2.ru','','']};"
     "var s=document.getElementById('modem800_apn_preset'),"
     "h=document.getElementById('modem800_preset');"
     "if(!s||!h)return;"
     "s.addEventListener('change',function(){var v=p[s.value];if(!v)return;"
     "document.getElementById('modem800_apn').value=v[0];"
     "document.getElementById('modem800_user').value=v[1];"
     "var pw=document.getElementById('modem800_pass');"
     "pw.value=v[2];pw.placeholder=v[2]?'':'не задан';"
     "h.value=s.value;});"
     "})();</script>\n"
     "<div class='call-settings'>\n"
     "<label class='chk'><input type='checkbox' name='modem_call_enabled' value='1'"
   ));
   if (getModemCallEnabled()) server.sendContent(F(" checked"));
   server.sendContent(F(
     "> Управление климатом входящим звонком</label>\n"
     "<div class='hint'>T-2CAN: TXD→GPIO35, RXD→GPIO38, RI→GPIO37. T-Call: встроенный SIM800 26/27/33, PWRKEY=4, POWER=23, RST=5; CAN занимает 13/34/18/19/14/25 и с модемом не конфликтует. GPIO35 — делитель АКБ, для CAN не используется. Питание T-2CAN — отдельные 5 В / 2 А.</div>\n"
   ));
   for (uint8_t i = 0; i < 5; i++) {
     server.sendContent(F("<label for='modem_call_num"));
     server.sendContent(String(i + 1));
     server.sendContent(F("'>Разрешённый номер "));
     server.sendContent(String(i + 1));
     server.sendContent(F("</label><input type='text' inputmode='tel' autocomplete='tel' id='modem_call_num"));
     server.sendContent(String(i + 1));
     server.sendContent(F("' name='modem_call_num"));
     server.sendContent(String(i + 1));
     server.sendContent(F("' value='"));
     sendNonEmpty(server, htmlEscapeAttr(getModemCallNumber(i)));
     server.sendContent(F("' placeholder='+79991234567'>\n"));
   }
   server.sendContent(F(
     "</div>\n"
     "</div>\n"
    "<label for='modem_pwrkey'>GPIO PWRKEY (0 — питание не управляется)</label>\n"
    "<input type='number' id='modem_pwrkey' name='modem_pwrkey' min='0' max='48' value='"
  ));
  server.sendContent(String(getModemPwrKey()));
  server.sendContent(F(
    "'>\n"
    "<label for='sim_limit_mb'>Лимит трафика SIM, МБ в месяц (0 — без лимита)</label>\n"
    "<input type='number' id='sim_limit_mb' name='sim_limit_mb' min='0' max='10240' step='1' value='"
  ));
  server.sendContent(String(getSimTrafficLimitMb()));
  {
    SimTrafficInfo simInfo = simTrafficInfo();
    server.sendContent(F("'>\n<div class='hint'>Сейчас за месяц: "));
    server.sendContent(String(simInfo.monthMb, 1));
    server.sendContent(F(" МБ"));
    if (simInfo.blocked) server.sendContent(F(" · лимит достигнут, HTTP через SIM выключен"));
    server.sendContent(F("</div>\n"));
  }
  server.sendContent(F(
    "<button type='submit' class='btn btn-save'>Сохранить</button>\n"
    "</div></details>\n"
    "<details class='section' data-section='power'><summary>Экономия энергии</summary><div class='section-body'>\n"
    "<label class='chk' style='margin-top:0'><input type='checkbox' name='sleep_enable' value='1'"
  ));
  if (getSleepEnabled()) server.sendContent(F(" checked"));
  server.sendContent(F(
    "> Глубокий сон при простое машины</label>\n"
    "<label class='chk' style='margin-top:0'><input type='checkbox' name='uds_enable' value='1'"
  ));
  if (getUdsEnabled()) server.sendContent(F(" checked"));
  server.sendContent(F(
    "> UDS-опрос кузова (передача, 12 В, plugged, скорость) — только когда машина не спит</label>\n"
    "<label class='chk' style='margin-top:0'><input type='checkbox' name='uds_tpms' value='1'"
  ));
  if (getUdsTpmsEnabled()) server.sendContent(F(" checked"));
  server.sendContent(F(
    "> Датчики давления в шинах (TPMS) установлены</label>\n"
    "<label for='sleep_after_h'>Уходить в сон после (часов простоя)</label>\n"
    "<input type='number' id='sleep_after_h' name='sleep_after_h' min='1' max='168' value='"
  ));
  server.sendContent(String(getSleepAfterHours()));
  server.sendContent(F(
    "'>\n"
    "<label for='wake_fast_min'>Пробуждаться каждые (мин, до 48 ч простоя)</label>\n"
    "<input type='number' id='wake_fast_min' name='wake_fast_min' min='1' max='1440' value='"
  ));
  server.sendContent(String(getWakeFastMinutes()));
  server.sendContent(F(
    "'>\n"
    "<label for='wake_slow_min'>Пробуждаться каждые (мин, после 48 ч простоя)</label>\n"
    "<input type='number' id='wake_slow_min' name='wake_slow_min' min='1' max='1440' value='"
  ));
  server.sendContent(String(getWakeSlowMinutes()));
  server.sendContent(F(
    "'>\n"
    "</div></details>\n"
    "<details class='section' data-section='charge'><summary>Ограничение зарядки</summary><div class='section-body'>\n"
    "<div class='hint'>Плата сама остановит зарядку, когда заряд батареи достигнет этого процента (0 = выключено). Работает без телефона: плата следит за SOC во время зарядки и подменяет кадр 0x1DB на EV-CAN.</div>\n"
    "<label for='charge_limit_pct'>Остановить зарядку при, % (0 или 70–95)</label>\n"
    "<input type='number' min='0' max='95' id='charge_limit_pct' name='charge_limit_pct' value='"
  ));
  server.sendContent(String(getChargeLimitPct()));
  server.sendContent(F(
    "'>\n"
    "</div></details>\n"
    "<details class='section' data-section='tariff'><summary>Тариф на электричество</summary><div class='section-body'>\n"
    "<div class='hint'>Цена за кВт·ч. Ночное окно плата использует при разбивке энергии поездок и зарядок. По умолчанию 00:00–07:00.</div>\n"
    "<label for='tariff_day'>День, ₽/кВт·ч</label><input type='number' step='0.01' min='0' id='tariff_day' name='tariff_day' value='"
  ));
  server.sendContent(String((float)tripLogTariffDay(), 2));
  server.sendContent(F(
    "'>\n<label for='tariff_night'>Ночь, ₽/кВт·ч</label><input type='number' step='0.01' min='0' id='tariff_night' name='tariff_night' value='"
  ));
  server.sendContent(String((float)tripLogTariffNight(), 2));
  server.sendContent(F(
    "'>\n<div style='display:flex;gap:10px'>"
    "<div style='flex:1'><label for='night_from'>Ночь с, час</label><input type='number' min='0' max='23' id='night_from' name='night_from' value='"
  ));
  server.sendContent(String((unsigned)tripLogNightFrom()));
  server.sendContent(F(
    "'></div><div style='flex:1'><label for='night_to'>Ночь до, час</label><input type='number' min='0' max='23' id='night_to' name='night_to' value='"
  ));
  server.sendContent(String((unsigned)tripLogNightTo()));
  server.sendContent(F(
    "'></div></div>\n"
    "<button type='submit' class='btn btn-save'>Сохранить</button>\n"
    "</div></details></div></form>\n"
    // Everything the board can change, rendered from the board's own table.
    // The fixed sections above are the ones a phone on the AP needs for
    // recovery; this list is the complete set and stays in sync by itself.
    "<div class='settings-list' style='margin:18px 16px 0'>\n"
    "<details class='section' data-section='allcfg'><summary>Дополнительные настройки</summary>\n"
    "<div class='section-body'>\n"
    "<div class='hint'>Только то, чего нет в разделах выше. Нужно редко; каждое поле сохраняется отдельно и применяется сразу, без перезагрузки.</div>\n"
    "<div id='all-cfg'><div class='hint'>Загружаем…</div></div>\n"
    "</div></details></div>\n"
    "<div class='settings-list' style='margin:18px 16px 0'>\n"
    "<details class='section' data-section='maint'><summary>Обслуживание<span>перезагрузка платы</span></summary>\n"
    "<div style='padding:4px 16px 16px'>\n"
    "<p style='font-size:13px;color:#8e8e93;margin:0 0 12px'>Полная перезагрузка, как кнопкой RESET. Настройки, Wi-Fi и история поездок сохраняются. Кнопку нужно удерживать 3 секунды.</p>\n"
    "<button type='button' id='reboot-btn' class='btn btn-save' style='background:#d93025'>Удерживайте 3 секунды</button>\n"
    "<div id='reboot-note' style='font-size:12px;color:#8e8e93;min-height:16px;margin-top:8px'></div>\n"
    "</div></details></div>\n"
    "<div style='padding:0 16px'><a href='/' class='btn btn-back'>Назад</a></div>\n"
    "<script>function showRemote(){var r=document.querySelector('input[name=remote_mode]:checked'),v=r?r.value:'0';document.querySelectorAll('[data-remote-panel]').forEach(function(p){p.hidden=(p.dataset.remotePanel!==v&&p.dataset.remotePanel!=='all')})}document.querySelectorAll('input[name=remote_mode]').forEach(function(r){r.addEventListener('change',showRemote)});showRemote();document.querySelectorAll('.section').forEach(function(s){s.addEventListener('toggle',function(){if(!s.open)return;document.querySelectorAll('.section[open]').forEach(function(o){if(o!==s)o.open=false});history.replaceState(null,'','#'+s.dataset.section)})});var h=location.hash.slice(1),d=h&&document.querySelector('[data-section=\"'+h+'\"]');if(d)d.open=true;(function(){var b=document.getElementById('reboot-btn');if(!b)return;var t=null,n=document.getElementById('reboot-note');function stop(){if(t){clearTimeout(t);t=null;b.textContent='Удерживайте 3 секунды'}}function start(e){e.preventDefault();b.textContent='Держите…';t=setTimeout(function(){t=null;b.textContent='Перезагружаем…';n.textContent='плата перезагрузится через несколько секунд';fetch('/reboot',{method:'POST',headers:{'X-Requested-With':'leaf'}}).catch(function(){})},3000)}b.addEventListener('pointerdown',start);['pointerup','pointerleave','pointercancel'].forEach(function(ev){b.addEventListener(ev,stop)})})();function netNote(t){var n=document.getElementById('wifi_nets_note');if(n)n.textContent=t||''}function formNote(t){var n=document.getElementById('net_form_note');if(n)n.textContent=t||''}function postJson(url,body,done){fetch(url,{method:'POST',cache:'no-store',headers:{'X-Requested-With':'leaf','Content-Type':'application/json'},body:JSON.stringify(body)}).then(function(r){if(r.status===403)return done('Сохранять можно только с адреса платы');if(r.status===409)return done('Такая сеть уже в списке');if(r.status===400)return done('Плата отклонила: список полон или данные слишком длинные');if(r.status===500)return done('Память платы заполнена — сеть не сохранена');if(!r.ok)return done('Ошибка '+r.status);return r.json().then(function(x){done(x&&x.error?x.error:null)})}).catch(function(){done('Плата не ответила')})}function openNetForm(idx,data){var f=document.getElementById('net-form');if(!f)return;document.getElementById('net_name').value=data?(data.name||''):'';document.getElementById('net_ssid').value=data?(data.ssid||''):'';document.getElementById('net_pass').value='';document.getElementById('net_pass').placeholder=(data&&data.pass_set)?'пароль сохранён — пусто не менять':'пароль (для открытой сети не нужен)';f.dataset.edit=(idx==null)?'':String(idx);var sb=document.getElementById('net-save-btn');if(sb)sb.textContent=(idx==null)?'Сохранить сеть':'Сохранить изменения';var sl=document.getElementById('net_scan_list');if(sl){sl.hidden=true;sl.textContent=''}formNote('');f.hidden=false;document.getElementById('net_name').focus()}function closeNetForm(){var f=document.getElementById('net-form');if(f)f.hidden=true}function loadNets(){var box=document.getElementById('wifi_nets');if(!box)return;fetch('/api/wifi_nets',{cache:'no-store'}).then(function(r){return r.json()}).then(function(j){box.textContent='';var nets=j.nets||[];if(!nets.length){var e=document.createElement('div');e.className='hint';e.textContent='Список пуст — добавьте сеть кнопкой ниже.';box.appendChild(e)}nets.forEach(function(n){var row=document.createElement('div');row.className='net-row'+(n.active?' active':'');var main=document.createElement('div');main.className='net-main';var nm=document.createElement('div');nm.className='net-name';nm.textContent=n.name||n.ssid||'(без имени)';var mt=document.createElement('div');mt.className='net-meta';mt.textContent='Wi-Fi: '+(n.ssid||'—')+(n.pass_set?'':' · без пароля');main.appendChild(nm);main.appendChild(mt);if(n.active){var tg=document.createElement('div');tg.className='net-tag';tg.textContent='подключена · '+(j.ip||'нет IP');main.appendChild(tg)}var ed=document.createElement('button');ed.type='button';ed.className='net-act';ed.textContent='Изменить';ed.onclick=function(){openNetForm(n.i,n)};var del=document.createElement('button');del.type='button';del.className='net-del';del.textContent='Удалить';del.onclick=function(){if(!confirm('Удалить сеть '+(n.ssid||'')+'?'))return;netNote('');postJson('/api/wifi_nets/remove',{i:n.i},function(err){if(err)netNote(err);loadNets()})};row.appendChild(main);row.appendChild(ed);row.appendChild(del);box.appendChild(row)});var note=(j.count||0)+' из '+(j.max||30)+' сетей';if(j.current)note+=' · сейчас подключена: '+j.current;netNote(note)}).catch(function(){netNote('Не удалось загрузить список сетей')})}function scanNets(){var box=document.getElementById('net_scan_list');if(!box)return;box.hidden=false;box.textContent='Ищем сети…';fetch('/api/wifi_scan',{cache:'no-store'}).then(function(r){return r.json()}).then(function(list){box.textContent='';if(!Array.isArray(list)||!list.length){box.textContent='Сети не найдены';return}list.forEach(function(n){var b=document.createElement('button');b.type='button';b.textContent=(n.ssid||'(без имени)')+' · '+n.rssi+' dBm'+(n.enc?' · 🔒':'');b.onclick=function(){document.getElementById('net_ssid').value=n.ssid||'';box.hidden=true;document.getElementById('net_pass').focus()};box.appendChild(b)})}).catch(function(){box.textContent='Ошибка сканирования'})}function saveNet(){var btn=document.getElementById('net-save-btn');if(!btn)return;var f=document.getElementById('net-form');var editing=(f&&f.dataset.edit!=='')?+f.dataset.edit:null;var ssid=(document.getElementById('net_ssid').value||'').trim();if(!ssid){formNote('Введите название сети или нажмите «Найти сети»');return}btn.disabled=true;formNote('Сохраняем…');var body={name:(document.getElementById('net_name').value||'').trim(),ssid:ssid,pass:document.getElementById('net_pass').value};if(editing!=null)body.i=editing;postJson(editing==null?'/api/wifi_nets/add':'/api/wifi_nets/update',body,function(err){btn.disabled=false;if(err){formNote(err);return}closeNetForm();loadNets()})}(function(){var a=document.getElementById('net-add-btn');if(a)a.onclick=function(){openNetForm(null,null)};var c=document.getElementById('net-cancel-btn');if(c)c.onclick=closeNetForm;var s=document.getElementById('net-save-btn');if(s)s.onclick=saveNet;var sc=document.getElementById('net-scan-btn');if(sc)sc.onclick=scanNets;var w=document.querySelector('[data-section=\"wifi\"]');if(w)w.addEventListener('toggle',function(){if(w.open)loadNets()});loadNets()})()</script>\n"
    "<script>(function(){var cfg=null,box=document.getElementById('all-cfg'),sec=document.querySelector('[data-section=allcfg]');if(!box)return;"
    "function esc(v){return String(v==null?'':v).replace(/&/g,'&amp;').replace(/</g,'&lt;').replace(/>/g,'&gt;').replace(/'/g,'&#39;').replace(/\"/g,'&quot;')}"
    "function opts(s){return String(s||'').split(';').filter(Boolean).map(function(p){var i=p.indexOf('=');return i<0?[p,p]:[p.slice(0,i),p.slice(i+1)]})}"
    "function field(it,v){var k=esc(it.key),lab=esc(it.label||it.key),hint=it.hint?\"<div class='hint'>\"+esc(it.hint)+'</div>':'';"
    "if(it.type==='bool'){var on=(v===true||v===1||v==='1');return \"<label class='chk' style='margin-top:10px'><input type='checkbox' data-k='\"+k+\"' data-t='bool'\"+(on?' checked':'')+'> '+lab+'</label>'+hint}"
    "if(it.type==='enum'){var o=opts(it.options).map(function(p){return \"<option value='\"+esc(p[0])+\"'\"+(String(v)===String(p[0])?' selected':'')+'>'+esc(p[1])+'</option>'}).join('');return \"<label>\"+lab+\"</label><select data-k='\"+k+\"' data-t='enum'>\"+o+'</select>'+hint}"
    "if(it.type==='int'||it.type==='number'){var b=(it.min!=null?\" min='\"+it.min+\"'\":'')+(it.max!=null?\" max='\"+it.max+\"'\":''),st=it.step||(it.type==='number'?'0.01':'1');"
    "return \"<label>\"+lab+\"</label><input type='number' data-k='\"+k+\"' data-t='num' step='\"+st+\"'\"+b+\" value='\"+esc(v)+\"'>\"+hint}"
    "if(it.type==='password'){return \"<label>\"+lab+\"</label><input type='password' data-k='\"+k+\"' data-t='pass' value='' placeholder='\"+(v?'сохранён — пустое поле не меняет':'не задан')+\"'>\"+hint}"
    "return \"<label>\"+lab+\"</label><input type='text' data-k='\"+k+\"' data-t='text' value='\"+esc(v)+\"'>\"+hint}"
    "function post(key,val,done){fetch('/api/config',{method:'POST',cache:'no-store',headers:{'X-Requested-With':'leaf','Content-Type':'application/json'},body:JSON.stringify({key:key,value:val})}).then(function(r){done(r.ok)}).catch(function(){done(false)})}"
    "function save(){var btn=document.getElementById('ac-save'),n=document.getElementById('ac-note'),vals=(cfg&&cfg.values)||{},jobs=[];"
    "Array.prototype.forEach.call(box.querySelectorAll('[data-k]'),function(el){var k=el.getAttribute('data-k'),t=el.getAttribute('data-t'),old=vals[k],v;"
    "if(t==='bool')v=el.checked?1:0;else if(t==='num'){if(el.value==='')return;v=Number(el.value)}else if(t==='enum')v=Number(el.value);else{if(el.value==='')return;v=el.value}"
    "var same=(t==='bool')?((old===true||old===1||old==='1')===(v===1)):(t==='pass'?false:String(old)===String(v));if(!same)jobs.push([k,v])});"
    "if(!jobs.length){n.textContent='Изменений нет.';return}"
    "btn.disabled=true;n.textContent='Сохраняем '+jobs.length+'…';var ok=0,err='';"
    "(function next(i){if(i>=jobs.length){btn.disabled=false;n.textContent='Сохранено '+ok+' из '+jobs.length+(err?' ('+err+')':'');setTimeout(render,1500);return}"
    "post(jobs[i][0],jobs[i][1],function(good){if(good)ok++;else err='плата отклонила '+jobs[i][0];next(i+1)})})(0)}"
    "function render(){fetch('/api/config',{cache:'no-store'}).then(function(r){return r.json()}).then(function(j){cfg=j;var sch=j.schema||[],gs=j.groups||[],vals=j.values||{};"
    // The sections above already own most keys; showing them twice was noise.
    // Wi-Fi is edited in its own list, not as raw ssid/password rows.
    "var taken={};Array.prototype.forEach.call(document.querySelectorAll('form [name]'),function(el){taken[el.name]=1});"
    "sch=sch.filter(function(it){return !taken[it.key]&&String(it.key).indexOf('wifi_')!==0});"
    "if(!sch.length){box.innerHTML=\"<div class='hint'>Дополнительных настроек нет.</div>\";return}"
    "var html='';gs.forEach(function(t,gi){var rows=sch.filter(function(it){return (Number(it.group)||0)===gi});if(!rows.length)return;html+=\"<div class='remote-panel-title'>\"+esc(t)+'</div>'+rows.map(function(it){return field(it,vals[it.key])}).join('')});"
    "var other=sch.filter(function(it){return (Number(it.group)||0)>=gs.length});if(other.length)html+=\"<div class='remote-panel-title'>Прочее</div>\"+other.map(function(it){return field(it,vals[it.key])}).join('');"
    "html+=\"<button type='button' class='btn btn-save' id='ac-save'>Сохранить изменённое</button><div class='hint' id='ac-note'></div>\";box.innerHTML=html;"
    "document.getElementById('ac-save').onclick=save}).catch(function(){box.innerHTML=\"<div class='hint'>Не удалось прочитать /api/config</div>\"})}"
    "if(sec)sec.addEventListener('toggle',function(){if(sec.open&&!cfg)render()});if(sec&&sec.open)render()})();</script>\n"
    "</div></div></body></html>\n"
  ));

  server.sendContent("");
}

#endif
