#include <WiFi.h>
#include <WebServer.h>
#include <U8g2lib.h>
#include <SPI.h>
#include "driver/twai.h"

// ================= НАСТРОЙКИ =================
const char* ssid = "твой вайфай";
const char* password = "пароль";

#define OLED_CS   16
#define OLED_DC   15
#define OLED_RES  17

#define CAN_TX    5
#define CAN_RX    4

#define UART_TX   25
#define UART_RX   26

U8G2_SSD1306_128X64_NONAME_F_4W_HW_SPI u8g2(U8G2_R0, OLED_CS, OLED_DC, OLED_RES);
WebServer server(80);

String lastCanLine = "";
bool canInitialized = false;
String canStatus = "INIT FAIL";
unsigned long lastDraw = 0;
unsigned long lastCanPoll = 0;
const unsigned long DRAW_INTERVAL = 1000;
const unsigned long CAN_POLL_INTERVAL = 10;

// ================= HTML =================
const char INDEX_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html><html><head><meta charset="UTF-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>ESP32 CAN Scanner</title>
<style>
body{font-family:monospace;background:#111;color:#0f0;margin:0;padding:20px;display:flex;justify-content:center;align-items:center;min-height:100vh;box-sizing:border-box}
.box{width:100%;max-width:760px}
.log{background:#000;border:1px solid #0f0;padding:10px;height:420px;overflow-y:auto;white-space:pre-wrap;font-size:13px;margin-bottom:10px}
.tx{color:#0f0}.rx{color:#0af}.err{color:#f55}.sys{color:#ff0}
input{width:100%;padding:12px;background:#000;color:#0f0;border:1px solid #0f0;font-family:monospace;font-size:14px;box-sizing:border-box}
button{margin-top:8px;padding:10px 20px;background:#0f0;color:#000;border:none;font-weight:bold;cursor:pointer;margin-right:6px}
button.clr{background:#555;color:#fff}
.status{font-size:12px;color:#888;margin-top:8px}
</style></head><body>
<div class="box">
<div class="log" id="log"></div>
<input id="inp" placeholder="ID DLC D0 D1 ...  напр: 130 8 01 21 00 00 01 00 00 00" onkeydown="if(event.key==='Enter')send()">
<button onclick="send()">Отправить</button>
<button class="clr" onclick="clearLog()">Очистить</button>
<div class="status" id="st">Wi-Fi: -- | CAN: --</div>
</div>
<script>
const logEl=document.getElementById('log'), inp=document.getElementById('inp'), st=document.getElementById('st');
let seen=0;
function addLine(cls,txt){
  const s=document.createElement('div');
  s.className=cls;
  s.textContent=txt;
  logEl.appendChild(s);
  logEl.scrollTop=logEl.scrollHeight;
}
function clearLog(){logEl.innerHTML='';seen=0;}
async function poll(){
  try{
    const r=await fetch('/poll?since='+seen);
    const d=await r.json();
    d.msgs.forEach(m=>{ addLine(m.dir==='TX'?'tx':(m.dir==='SYS'?'sys':'rx'), m.line); });
    seen=d.total;
    st.textContent='Wi-Fi: '+d.wifi+' | CAN: '+d.can;
  }catch(e){}
}
async function send(){
  const t=inp.value.trim();
  if(!t)return;
  try{
    const r=await fetch('/send?cmd='+encodeURIComponent(t));
    if(!r.ok) addLine('err','HTTP '+r.status);
  }catch(e){ addLine('err','network error'); }
  inp.value='';
  poll();
}
setInterval(poll,800);
poll();
</script></body></html>
)rawliteral";

// ================= CAN =================
bool initCAN() {
  twai_general_config_t g = TWAI_GENERAL_CONFIG_DEFAULT((gpio_num_t)CAN_TX, (gpio_num_t)CAN_RX, TWAI_MODE_NORMAL);
  twai_timing_config_t t = TWAI_TIMING_CONFIG_250KBITS();
  twai_filter_config_t f = TWAI_FILTER_CONFIG_ACCEPT_ALL();
  if (twai_driver_install(&g, &t, &f) != ESP_OK) return false;
  if (twai_start() != ESP_OK) return false;
  return true;
}

// ================= LOG =================
#define MAX_LOG 300
String logDir[MAX_LOG];
String logTxt[MAX_LOG];
int logHead = 0;
int logCount = 0;
unsigned long logTotal = 0;

void pushLog(const char* dir, String text) {
  logDir[logHead] = dir;
  logTxt[logHead] = text;
  logHead = (logHead + 1) % MAX_LOG;
  if (logCount < MAX_LOG) logCount++;
  logTotal++;
}

// ================= ПАРСЕР (без ограничений) =================
// Поддерживает:
//   "130 8 01 21 00 00 01 00 00 00"   ID DLC D0..D7
//   "130 01 21 00 00 01 00 00 00"     ID D0..D7 (DLC = кол-во байт)
//   "000 1 02"                        broadcast
//   "130#8#0121000001000000"          компактный hex
bool parseAndSend(String input) {
  input.trim();
  if (input.length() == 0) return false;

  uint32_t id = 0;
  uint8_t dlc = 0;
  uint8_t data[8] = {0};

  int hash1 = input.indexOf('#');
  if (hash1 > 0) {
    // Формат: ID#DLC#HEXDATA
    int hash2 = input.indexOf('#', hash1 + 1);
    if (hash2 < 0) return false;
    id = strtoul(input.substring(0, hash1).c_str(), NULL, 16);
    dlc = input.substring(hash1 + 1, hash2).toInt();
    String hex = input.substring(hash2 + 1);
    if (dlc > 8) dlc = 8;
    for (int i = 0; i < dlc; i++) {
      String b = hex.substring(i * 2, i * 2 + 2);
      if (b.length() < 2) return false;
      data[i] = strtoul(b.c_str(), NULL, 16);
    }
  } else {
    String parts[12];
    int n = 0;
    String cur = "";
    for (unsigned int i = 0; i < input.length() && n < 12; i++) {
      char c = input[i];
      if (c == ' ' || c == ',' || c == '\t') {
        if (cur.length()) { parts[n++] = cur; cur = ""; }
      } else cur += c;
    }
    if (cur.length() && n < 12) parts[n++] = cur;
    if (n < 2) return false;

    id = strtoul(parts[0].c_str(), NULL, 16);

    // Второй токен: если это ровно 2 hex-символа и дальше есть ещё токены,
    // считаем его байтом данных (DLC = n-1). Иначе — это DLC.
    String second = parts[1];
    bool secondIsData = (second.length() == 2 && n > 2 &&
                         isxdigit(second[0]) && isxdigit(second[1]));
    int dataStart;
    if (secondIsData) {
      dlc = n - 1;
      dataStart = 1;
    } else {
      dlc = second.toInt();
      dataStart = 2;
    }
    if (dlc > 8) dlc = 8;
    if ((int)(n - dataStart) < dlc) return false;

    for (int i = 0; i < dlc; i++) {
      data[i] = (uint8_t)strtoul(parts[dataStart + i].c_str(), NULL, 16);
    }
  }

  twai_message_t msg;
  msg.identifier = id;
  msg.extd = 0;
  msg.rtr = 0;
  msg.data_length_code = dlc;
  for (int i = 0; i < dlc; i++) msg.data[i] = data[i];

  esp_err_t res = twai_transmit(&msg, pdMS_TO_TICKS(200));
  if (res == ESP_OK) {
    canStatus = "TX OK";
    return true;
  } else {
    canStatus = "TX ERR";
    return false;
  }
}

String formatCanMsg(const char* prefix, twai_message_t &msg) {
  String s = String(prefix) + " ID:0x";
  char buf[8];
  sprintf(buf, "%03X", msg.identifier);
  s += buf;
  s += " DLC:";
  s += String(msg.data_length_code);
  s += " Data:";
  for (int i = 0; i < msg.data_length_code; i++) {
    sprintf(buf, " %02X", msg.data[i]);
    s += buf;
  }
  return s;
}

// ================= ПРИЁМ CAN =================
void pollCAN() {
  if (!canInitialized) return;
  twai_message_t msg;
  while (twai_receive(&msg, 0) == ESP_OK) {
    String s = formatCanMsg("RX", msg);
    lastCanLine = s;
    pushLog("RX", s);
    Serial.println(s);
    Serial2.println(s);   // дублирование в UART2
  }
}

// ================= ПРИЁМ ИЗ SERIAL (UART0/USB) =================
String serialBuf = "";
void pollSerial() {
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\n' || c == '\r') {
      if (serialBuf.length()) {
        String cmd = serialBuf;
        serialBuf = "";
        bool ok = parseAndSend(cmd);
        String line = String(ok ? "TX " : "TX FAIL: ") + cmd;
        pushLog("TX", line);
        Serial.println(line);
        Serial2.println(line);
        lastDraw = 0;
      }
    } else if (serialBuf.length() < 64) {
      serialBuf += c;
    }
  }
}

// ================= ПРИЁМ ИЗ UART2 =================
String serial2Buf = "";
void pollSerial2() {
  while (Serial2.available()) {
    char c = (char)Serial2.read();
    if (c == '\n' || c == '\r') {
      if (serial2Buf.length()) {
        String cmd = serial2Buf;
        serial2Buf = "";
        bool ok = parseAndSend(cmd);
        String line = String(ok ? "TX " : "TX FAIL: ") + cmd;
        pushLog("TX", line);
        Serial.println(line);
        Serial2.println(line);
        lastDraw = 0;
      }
    } else if (serial2Buf.length() < 64) {
      serial2Buf += c;
    }
  }
}

// ================= OLED =================
void drawSignalBars(int x, int y, long rssi) {
  int bars;
  if (rssi >= -55) bars = 4;
  else if (rssi >= -65) bars = 3;
  else if (rssi >= -75) bars = 2;
  else if (rssi >= -85) bars = 1;
  else bars = 0;
  const int w = 3, gap = 2;
  const int h[4] = {4, 7, 10, 13};
  for (int i = 0; i < 4; i++) {
    int bx = x + i * (w + gap);
    if (i < bars) u8g2.drawBox(bx, y - h[i], w, h[i]);
    else u8g2.drawFrame(bx, y - h[i], w, h[i]);
  }
}

void drawScreen() {
  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_6x10_tf);

  // Строка 1: WiFi + палочки
  u8g2.drawStr(0, 10, "WiFi");
  if (WiFi.status() == WL_CONNECTED) {
    drawSignalBars(100, 11, WiFi.RSSI());
  } else {
    u8g2.drawStr(40, 10, "OFF");
  }

  // Строка 2: IP-адрес
  u8g2.setCursor(0, 24);
  if (WiFi.status() == WL_CONNECTED) {
    u8g2.print(WiFi.localIP());
  } else {
    u8g2.print("no IP");
  }

  // Строка 3: CAN статус
  u8g2.setCursor(0, 36);
  u8g2.print("CAN: ");
  u8g2.print(canInitialized ? canStatus : String("INIT FAIL"));

  u8g2.drawLine(0, 40, 128, 40);

  // Строка 4: последнее CAN
  u8g2.setFont(u8g2_font_5x7_tf);
  u8g2.setCursor(0, 50);
  String rxShow = lastCanLine.length() > 24 ? lastCanLine.substring(0, 24) : lastCanLine;
  u8g2.print(rxShow);

  // Строка 5: подсказка
  u8g2.setFont(u8g2_font_5x7_tf);
  u8g2.setCursor(0, 62);
  u8g2.print("ready");

  u8g2.sendBuffer();
}

// ================= WEB =================
void handleRoot() {
  server.send(200, "text/html; charset=utf-8", INDEX_HTML);
}

void handlePoll() {
  unsigned long since = 0;
  if (server.hasArg("since")) since = server.arg("since").toInt();

  String json = "{\"total\":" + String(logTotal) + ",\"msgs\":[";
  unsigned long start = (since > logTotal - logCount) ? since : (logTotal - logCount);
  bool first = true;
  for (unsigned long i = start; i < logTotal; i++) {
    int idx = (logHead - (int)(logTotal - i) + MAX_LOG * 2) % MAX_LOG;
    if (!first) json += ",";
    first = false;
    json += "{\"dir\":\"" + logDir[idx] + "\",\"line\":\"";
    String t = logTxt[idx];
    t.replace("\\", "\\\\");
    t.replace("\"", "\\\"");
    json += t + "\"}";
  }
  json += "],\"wifi\":\"" + String(WiFi.status() == WL_CONNECTED ? "OK" : "OFF") + "\",\"can\":\"" + (canInitialized ? canStatus : String("INIT FAIL")) + "\"}";
  server.send(200, "application/json", json);
}

void handleSend() {
  if (!server.hasArg("cmd")) { server.send(400, "text/plain", "no cmd"); return; }
  String in = server.arg("cmd");
  bool ok = parseAndSend(in);
  String line = String(ok ? "TX " : "TX FAIL: ") + in;
  pushLog("TX", line);
  Serial.println(line);
  Serial2.println(line);
  lastDraw = 0;
  server.send(200, "text/plain", ok ? "OK" : "FAIL");
}

// ================= SETUP / LOOP =================
void setup() {
  Serial.begin(115200);
  Serial2.begin(115200, SERIAL_8N1, UART_RX, UART_TX);

  u8g2.begin();
  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_ncenB10_tr);
  u8g2.drawStr(10, 30, "Booting...");
  u8g2.sendBuffer();

  WiFi.begin(ssid, password);
  while (WiFi.status() != WL_CONNECTED) { delay(500); Serial.print("."); }
  Serial.println("\nIP: " + WiFi.localIP().toString());

  canInitialized = initCAN();
  canStatus = canInitialized ? "OK" : "INIT FAIL";
  Serial.println(canInitialized ? "CAN OK" : "CAN FAIL");
  Serial2.println(canInitialized ? "CAN OK" : "CAN FAIL");

  server.on("/", handleRoot);
  server.on("/poll", handlePoll);
  server.on("/send", handleSend);
  server.begin();

  pushLog("SYS", "Scanner ready, IP " + WiFi.localIP().toString());
  drawScreen();
}

void loop() {
  server.handleClient();
  pollSerial();
  pollSerial2();

  if (millis() - lastCanPoll > CAN_POLL_INTERVAL) {
    lastCanPoll = millis();
    pollCAN();
  }
  if (millis() - lastDraw > DRAW_INTERVAL) {
    lastDraw = millis();
    drawScreen();
  }
}