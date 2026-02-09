#include <Arduino.h>
#include <SPI.h>
#include <Ethernet2.h>
#include <ArduinoHttpClient.h>
#include <Preferences.h>
#include <Dns.h>
#include <ArduinoJson.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

// --- 表示設定 ---
#define SCREEN_WIDTH 128
#define SCREEN_HEIGHT 64
Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, -1);

// --- 設定・ピン ---
#define DEVICE_ID "ALARM_UNIT_01"
const char* serverAddress = "192.168.11.34"; 
int serverPort = 8080;

#define MONITOR_INTERVAL_MS 10000
#define MONITOR_TIMEOUT_MS 30000
#define DNS_REFRESH_INTERVAL_MS 300000

#define PIN_ALARM_SIGNAL  25
#define PIN_MUTE_SIGNAL   26
#define PIN_LOCAL_BUTTON  27
#define PIN_W5500_CS      5
#define PIN_W5500_RST     22

// --- 構造体・変数 ---
struct MonitorConfig {
  String host;
  int port;
  int minStatusCode;
  int maxStatusCode;
  bool enabled;
};

MonitorConfig monitorConfig = {"", 80, 200, 299, false};
unsigned long lastMonitorCheckTime = 0;
unsigned long lastMonitorResponseTime = 0;
unsigned long lastDnsRefreshTime = 0;
bool monitorServerAlive = true;
bool hasTriggeredAlarm = false;
IPAddress cachedMonitorIP;
bool hasCachedIP = false;

enum AlarmState { STATE_NORMAL = 0, STATE_ALARM_ACTIVE = 1, STATE_MUTE_TEMP = 2, STATE_MUTE_PERM = 3 };
AlarmState currentStatus = STATE_NORMAL;
AlarmState lastStatus = STATE_NORMAL;
volatile bool localVerified = false;
volatile bool statusChanged = false;
int muteRemainingSeconds = 0;

Preferences pref;
byte mac[] = { 0xDE, 0xAD, 0xBE, 0xEF, 0xFE, 0xED };
EthernetClient netClient;
WebSocketClient* wsClient = nullptr;

// --- プロトタイプ ---
void taskControl(void *p); void taskNetwork(void *p); void taskMonitor(void *p); void taskDisplay(void *p);
void sendCurrentStatus(); void handleMonitorConfig(String msg); bool resolveDNS(const char* host, IPAddress& result);

// --- UI: 淡々とした英語表示 (Adafruit GFX) ---
void taskDisplay(void *p) {
  if(!display.begin(SSD1306_SWITCHCAPVCC, 0x3C)) for(;;);
  for (;;) {
    display.clearDisplay();
    display.setTextSize(1);
    display.setTextColor(SSD1306_WHITE);

    display.setCursor(0, 0);
    display.print("IP  : "); display.println(Ethernet.localIP());
    display.print("SRV : "); display.print(wsClient && wsClient->connected() ? "OK" : "NG");
    display.setCursor(80, 8);
    display.print(localVerified ? "[AUTH]" : "");

    display.setCursor(0, 24);
    display.print("MON : ");
    if(monitorConfig.enabled) {
      display.print(monitorServerAlive ? "PASS" : "FAIL");
    } else {
      display.print("OFF");
    }

    display.setCursor(0, 48);
    display.print("ST  : ");
    switch(currentStatus) {
      case STATE_ALARM_ACTIVE: display.print("ALARM"); break;
      case STATE_MUTE_TEMP:   display.print("MUTE/"); display.print(muteRemainingSeconds); break;
      case STATE_MUTE_PERM:   display.print("MUTE/P"); break;
      default:                display.print("READY"); break;
    }

    display.setCursor(85, 48);
    display.print(hasTriggeredAlarm ? "(!)" : "");

    display.display();
    vTaskDelay(pdMS_TO_TICKS(1000));
  }
}

// --- setup ---
void setup() {
  Serial.begin(115200);
  pinMode(PIN_W5500_RST, OUTPUT); digitalWrite(PIN_W5500_RST, LOW); delay(100); digitalWrite(PIN_W5500_RST, HIGH); delay(500);
  pinMode(PIN_ALARM_SIGNAL, OUTPUT); pinMode(PIN_MUTE_SIGNAL, OUTPUT); pinMode(PIN_LOCAL_BUTTON, INPUT_PULLUP);

  pref.begin("alarm_sys", false);
  currentStatus = (AlarmState)pref.getInt("state", 0);
  localVerified = pref.getBool("verified", false);
  muteRemainingSeconds = pref.getInt("mute_sec", 0);
  monitorConfig.host = pref.getString("mon_host", "");
  monitorConfig.port = pref.getInt("mon_port", 80);
  monitorConfig.minStatusCode = pref.getInt("mon_min", 200);
  monitorConfig.maxStatusCode = pref.getInt("mon_max", 299);
  monitorConfig.enabled = pref.getBool("mon_en", false);

  lastMonitorResponseTime = millis();
  xTaskCreatePinnedToCore(taskControl, "Control", 4096, NULL, 5, NULL, 0);
  xTaskCreatePinnedToCore(taskNetwork, "Network", 8192, NULL, 1, NULL, 1);
  xTaskCreatePinnedToCore(taskMonitor, "Monitor", 6144, NULL, 2, NULL, 0);
  xTaskCreatePinnedToCore(taskDisplay, "Display", 4096, NULL, 1, NULL, 1);
}

// --- 制御タスク ---
void taskControl(void *p) {
  bool lastBtn = HIGH; unsigned long oneSec = millis();
  for (;;) {
    bool btn = digitalRead(PIN_LOCAL_BUTTON);
    if (lastBtn == HIGH && btn == LOW) {
      if (currentStatus == STATE_NORMAL) { currentStatus = STATE_ALARM_ACTIVE; localVerified = false; statusChanged = true; hasTriggeredAlarm = false; }
      else if (currentStatus == STATE_MUTE_PERM) { if (!localVerified) { localVerified = true; statusChanged = true; } }
      else { currentStatus = STATE_MUTE_TEMP; muteRemainingSeconds = 600; localVerified = true; statusChanged = true; }
      vTaskDelay(pdMS_TO_TICKS(200));
    }
    lastBtn = btn;
    if (millis() - oneSec >= 1000) {
      oneSec = millis();
      if (currentStatus == STATE_MUTE_TEMP && muteRemainingSeconds > 0) {
        muteRemainingSeconds--;
        if (muteRemainingSeconds == 0) { currentStatus = STATE_ALARM_ACTIVE; statusChanged = true; }
      }
      pref.putInt("state", (int)currentStatus); pref.putBool("verified", localVerified); pref.putInt("mute_sec", muteRemainingSeconds);
    }
    if (currentStatus != lastStatus) {
      if (currentStatus == STATE_ALARM_ACTIVE) { digitalWrite(PIN_ALARM_SIGNAL, LOW); digitalWrite(PIN_MUTE_SIGNAL, LOW); vTaskDelay(pdMS_TO_TICKS(500)); digitalWrite(PIN_ALARM_SIGNAL, HIGH); }
      else if (currentStatus == STATE_MUTE_TEMP || currentStatus == STATE_MUTE_PERM) { digitalWrite(PIN_MUTE_SIGNAL, HIGH); vTaskDelay(pdMS_TO_TICKS(1000)); digitalWrite(PIN_ALARM_SIGNAL, HIGH); vTaskDelay(pdMS_TO_TICKS(1000)); digitalWrite(PIN_MUTE_SIGNAL, LOW); }
      else if (currentStatus == STATE_NORMAL) { digitalWrite(PIN_ALARM_SIGNAL, LOW); digitalWrite(PIN_MUTE_SIGNAL, LOW); hasTriggeredAlarm = false; }
      lastStatus = currentStatus;
    }
    vTaskDelay(pdMS_TO_TICKS(20));
  }
}

// --- ネットワークタスク (WebSocket) ---
void taskNetwork(void *p) {
  Ethernet.init(PIN_W5500_CS);
  for (;;) {
    if (Ethernet.localIP()[0] == 0) { if (Ethernet.begin(mac) == 0) { vTaskDelay(pdMS_TO_TICKS(5000)); continue; } }
    if (wsClient == nullptr || !wsClient->connected()) {
      if (wsClient) { wsClient->stop(); delete wsClient; wsClient = nullptr; }
      netClient.stop(); vTaskDelay(pdMS_TO_TICKS(2000));
      wsClient = new WebSocketClient(netClient, serverAddress, serverPort); wsClient->begin();
      if (wsClient && wsClient->connected()) sendCurrentStatus(); else { vTaskDelay(pdMS_TO_TICKS(5000)); continue; }
    }
    int sz = wsClient->parseMessage();
if (sz > 0) {
      String msg = wsClient->readString();
      if (msg.indexOf("clear_alarm") != -1 && localVerified) {
        currentStatus = STATE_NORMAL;
        statusChanged = true;
        // 復旧操作をしたので、監視タイマーを今からカウントし直す
        lastMonitorResponseTime = millis(); 
        hasTriggeredAlarm = false; 
      }
      else if (msg.indexOf("mute_alarm") != -1) {
        currentStatus = STATE_MUTE_PERM;
        statusChanged = true;
        // ミュート操作時も監視タイマーをリセット
        lastMonitorResponseTime = millis(); 
      }
      else if (msg.indexOf("reboot") != -1) ESP.restart();
      else if (msg.indexOf("\"type\":\"set_monitor\"") != -1) handleMonitorConfig(msg);
    }
    if (statusChanged && wsClient && wsClient->connected()) { sendCurrentStatus(); statusChanged = false; }
    vTaskDelay(pdMS_TO_TICKS(100));
  }
}

// --- 監視タスク ---
void taskMonitor(void *p) {
  EthernetClient mClient;
  for (;;) {
    unsigned long now = millis();
    if (!monitorConfig.enabled || monitorConfig.host.length() == 0) {
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }

    // --- 1. DNS解決のデバッグ ---
    if (!hasCachedIP || (now - lastDnsRefreshTime >= DNS_REFRESH_INTERVAL_MS)) {
      lastDnsRefreshTime = now;
      Serial.print("[DNS] Resolving: "); Serial.println(monitorConfig.host);
      if (resolveDNS(monitorConfig.host.c_str(), cachedMonitorIP)) {
        hasCachedIP = true;
        Serial.print("[DNS] Success: "); Serial.println(cachedMonitorIP);
      } else {
        Serial.println("[DNS] Failed");
      }
    }

    // --- 2. HTTPリクエストのデバッグ ---
    if (hasCachedIP && (now - lastMonitorCheckTime >= MONITOR_INTERVAL_MS)) {
      lastMonitorCheckTime = now;
      Serial.print("[HTTP] Connecting to "); Serial.println(cachedMonitorIP);
      
      HttpClient http = HttpClient(mClient, cachedMonitorIP, monitorConfig.port);
      http.connectionKeepAlive(); // 接続を安定させる

      // 標準的なヘッダーを付与（HostヘッダーがないとFAILになるサーバーが多いです）
      http.beginRequest();
      http.get("/");
      http.sendHeader("Host", monitorConfig.host.c_str());
      http.sendHeader("User-Agent", "ESP32-Monitor");
      http.endRequest();

      int code = http.responseStatusCode();
      Serial.print("[HTTP] Result Code: "); Serial.println(code);

      if (code >= monitorConfig.minStatusCode && code <= monitorConfig.maxStatusCode) {
        lastMonitorResponseTime = now;
        if (!monitorServerAlive) {
          monitorServerAlive = true;
          Serial.println("[STATE] Monitor Server RECOVERED");
          // 自動復帰ロジック
          if (currentStatus == STATE_ALARM_ACTIVE && hasTriggeredAlarm) {
            currentStatus = STATE_NORMAL;
            statusChanged = true;
            hasTriggeredAlarm = false;
            Serial.println("[STATE] Auto-cleared Alarm");
          }
        }
      } else {
        Serial.println("[HTTP] Invalid Status Code");
      }
      http.stop();
    }

    // --- 3. タイムアウト判定のデバッグ ---
    unsigned long elapsed = now - lastMonitorResponseTime;
    if (elapsed > MONITOR_TIMEOUT_MS) {
      if (monitorServerAlive) {
        monitorServerAlive = false;
        Serial.print("[STATE] Monitor TIMEOUT! Elapsed: "); Serial.print(elapsed / 1000); Serial.println("s");
      }
      
      if (currentStatus == STATE_NORMAL && !hasTriggeredAlarm) {
        currentStatus = STATE_ALARM_ACTIVE;
        localVerified = false;
        statusChanged = true;
        hasTriggeredAlarm = true;
        Serial.println("[ACTION] !!! ALARM TRIGGERED BY MONITOR !!!");
      }
    }
    vTaskDelay(pdMS_TO_TICKS(1000));
  }
}
// --- 各種関数 ---
void sendCurrentStatus() {
  if (!wsClient || !wsClient->connected()) return;
  String t = (currentStatus == STATE_ALARM_ACTIVE) ? "alarm_on" : (currentStatus == STATE_NORMAL ? "alarm_off" : "muted");
  wsClient->beginMessage(TYPE_TEXT);
  wsClient->print("{\"type\":\"" + t + "\",\"device_id\":\"" + String(DEVICE_ID) + "\",\"verified\":" + String(localVerified ? "true" : "false") + "}");
  wsClient->endMessage();
}

void handleMonitorConfig(String msg) {
  StaticJsonDocument<512> doc;
  if (deserializeJson(doc, msg)) return;
  if (doc.containsKey("host")) {
    monitorConfig.host = doc["host"].as<String>();
    monitorConfig.port = doc["port"] | 80;
    monitorConfig.minStatusCode = doc["min_status"] | 200;
    monitorConfig.maxStatusCode = doc["max_status"] | 299;
    monitorConfig.enabled = doc["enabled"] | true;
    pref.putString("mon_host", monitorConfig.host); pref.putInt("mon_port", monitorConfig.port);
    pref.putInt("mon_min", monitorConfig.minStatusCode); pref.putInt("mon_max", monitorConfig.maxStatusCode);
    pref.putBool("mon_en", monitorConfig.enabled);
    hasCachedIP = false; lastMonitorResponseTime = millis(); hasTriggeredAlarm = false;
  }
}

bool resolveDNS(const char* host, IPAddress& result) {
  DNSClient dns; dns.begin(Ethernet.dnsServerIP());
  return (dns.getHostByName(host, result) == 1);
}

void loop() { vTaskDelete(NULL); }