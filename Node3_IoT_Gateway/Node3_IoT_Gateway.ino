/**
 * ==============================================================================
 * PROJEK : Simulator Dual-Node SAE J1939 ECU Caterpillar 950L (IoT Enhanced)
 * MODUL  : Node 3 - IoT Gateway (SAE J1939 CAN Bus to MQTT QoS 1)
 * PROTOKOL: SAE J1939 (CAN 2.0B 29-bit Extended @ 500 kbps) + Wi-Fi STA +
 *           WiFiManager + MQTT.h (QoS 1) + EMQX Cloud
 * HARDWARE: ESP32 DevKit V1 (FreeRTOS Dual-Core) + Transceiver CAN SN65HVD230
 * INTERFACE: TWAI CAN Bus (CTX: GPIO 21, CRX: GPIO 22) paralel ke CAN_H & CAN_L
 * ==============================================================================
 */

#include "driver/twai.h"
#include <ArduinoJson.h>
#include <MQTT.h> // Library Resmi: 256dpi/arduino-mqtt (Bukan PubSubClient)
#include <WiFi.h>
#include <WiFiManager.h>
#include <ESPmDNS.h>
#include <WiFiUdp.h>
#include <ArduinoOTA.h>
#include <FS.h>
using namespace fs;
#include <WebServer.h>
#include <Update.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

// ------------------------------------------------------------------------------
// KONFIGURASI SISTEM WIFI OTA (OVER-THE-AIR)
// ------------------------------------------------------------------------------
const char *ota_hostname = "CAT950L-Node3-Gateway"; // Hostname unik mDNS Node 3

WebServer otaServer(80);
bool otaInitialized = false;

// ------------------------------------------------------------------------------
// KONFIGURASI PIN & PERIFERAL TWAI CAN BUS (SN65HVD230)
// ------------------------------------------------------------------------------
#define CAN_TX_PIN     21 // Terhubung ke CTX / TXD Modul Transceiver SN65HVD230 Node 3
#define CAN_RX_PIN     22 // Terhubung ke CRX / RXD Modul Transceiver SN65HVD230 Node 3
#define PIN_STATUS_LED 2  // Onboard Blue LED ESP32

// KONFIGURASI OLED I2C 128x64 (SSD1306 - Remapped karena GPIO 21/22 dipakai CAN TWAI)
#define OLED_SDA_PIN   16 // RX2 -> SDA OLED
#define OLED_SCL_PIN   17 // TX2 -> SCL OLED
#define OLED_WIDTH     128
#define OLED_HEIGHT    64
#define OLED_I2C_ADDR  0x3C

Adafruit_SSD1306 oled(OLED_WIDTH, OLED_HEIGHT, &Wire, -1);

// ------------------------------------------------------------------------------
// DEFINISI PARAMETER GROUP NUMBER (PGN) PROTOKOL SAE J1939
// ------------------------------------------------------------------------------
#define PGN_REQUEST  59904 // 0xEA00 - SAE J1939 Request PGN
#define PGN_EEC1     61444 // 0xF004 - Electronic Engine Controller 1 (RPM, SPN 190)
#define PGN_EEC2     61443 // 0xF003 - Electronic Engine Controller 2 (Engine Load, SPN 92)
#define PGN_ET1      65262 // 0xFEEE - Engine Temperature 1 (Coolant Temp, SPN 110)
#define PGN_IC1      65270 // 0xFEF6 - Intake/Exhaust Conditions 1 (MAP Boost, SPN 102)
#define PGN_CCVS     65265 // 0xFEF1 - Cruise Control / Vehicle Speed (Ground Speed, SPN 84)
#define PGN_VEP1     65271 // 0xFEF7 - Vehicle Electrical Power 1 (System Voltage, SPN 168)
#define PGN_GW_STAT  65280 // 0xFF00 - Proprietary B Gateway Status Broadcast
#define PGN_GW_NET   65281 // 0xFF01 - Proprietary B Gateway IPv4 & 32-bit TX Count
#define PGN_GW_SSID  65282 // 0xFF02 - Proprietary B Gateway Wi-Fi SSID (Chunked)

#define SOURCE_ADDR_ENGINE  0x00 // Source Address Engine #1 SAE J1939
#define SOURCE_ADDR_GATEWAY 0x27 // Source Address Gateway/Telematics SAE J1939

// ISO 15765-4 / OBD-II CAN (11-bit Standard ID)
constexpr uint32_t ISO_OBD_RESP_ECU_ID  = 0x7E8;
constexpr uint8_t  ISO_SVC_CURRENT_RESP = 0x41;

// ------------------------------------------------------------------------------
// KONFIGURASI MQTT BROKER (EMQX CLOUD)
// ------------------------------------------------------------------------------
const char *mqtt_host = "broker.emqx.io"; // Atau host EMQX Cloud: "[EMQX_BROKER_HOST]"
const int mqtt_port = 1883;               // Port TCP standar (atau 8883 untuk TLS)
const char *mqtt_user = "emqx";           // Kredensial autentikasi EMQX
const char *mqtt_pass = "public";         // Password EMQX
char mqtt_client_id[40] = "ESP32_CAT950L_Gateway"; // Diisi unik berbasis MAC saat boot

// TOPIK MQTT
const char *TOPIC_TELEMETRY = "cat950l/telemetry";
const char *TOPIC_ALERTS    = "cat950l/alerts";
const char *TOPIC_STATUS    = "cat950l/status";
const char *TOPIC_CANRAW    = "cat950l/canraw";

// ------------------------------------------------------------------------------
// OBJEK JARINGAN & MQTT
// ------------------------------------------------------------------------------
WiFiClient netClient;
MQTTClient mqttClient(1024); // Buffer payload hingga 1024 byte

// ------------------------------------------------------------------------------
// STRUKTUR DATA INTER-CORE QUEUE
// ------------------------------------------------------------------------------
uint32_t makeJ1939Id(uint8_t priority, uint32_t pgn, uint8_t sourceAddress) {
  return ((uint32_t)(priority & 0x07) << 26) |
         ((uint32_t)(pgn & 0x3FFFF) << 8) |
         ((uint32_t)(sourceAddress & 0xFF));
}

struct IngestedTelemetry {
  char jsonString[256];
  uint8_t state;
};

struct CanRawBatch {
  char jsonString[600];
};

struct GatewayStatusSnapshot {
  bool wifiConnected;
  bool mqttConnected;
  int8_t rssi;
  uint8_t ip[4];
  uint32_t txCount;
  char ssid[29];

  void transmitStat() const {
    twai_message_t tx_msg = {};
    tx_msg.identifier = makeJ1939Id(6, PGN_GW_STAT, SOURCE_ADDR_GATEWAY);
    tx_msg.extd = 1;
    tx_msg.rtr = 0;
    tx_msg.data_length_code = 8;

    int rssiClamped = (rssi < -100) ? -100 : (rssi > 0 ? 0 : rssi);
    tx_msg.data[0] = wifiConnected ? 1 : 0;
    tx_msg.data[1] = mqttConnected ? 1 : 0;
    tx_msg.data[2] = (uint8_t)(rssiClamped + 100);
    tx_msg.data[3] = (uint8_t)(txCount & 0xFF);
    tx_msg.data[4] = (uint8_t)((txCount >> 8) & 0xFF);
    tx_msg.data[5] = ip[2];
    tx_msg.data[6] = ip[3];
    tx_msg.data[7] = (uint8_t)((txCount >> 16) & 0xFF);
    twai_transmit(&tx_msg, pdMS_TO_TICKS(2));
  }

  void transmitNet() const {
    twai_message_t tx_msg = {};
    tx_msg.identifier = makeJ1939Id(6, PGN_GW_NET, SOURCE_ADDR_GATEWAY);
    tx_msg.extd = 1;
    tx_msg.rtr = 0;
    tx_msg.data_length_code = 8;

    tx_msg.data[0] = ip[0];
    tx_msg.data[1] = ip[1];
    tx_msg.data[2] = ip[2];
    tx_msg.data[3] = ip[3];
    tx_msg.data[4] = (uint8_t)(txCount & 0xFF);
    tx_msg.data[5] = (uint8_t)((txCount >> 8) & 0xFF);
    tx_msg.data[6] = (uint8_t)((txCount >> 16) & 0xFF);
    tx_msg.data[7] = (uint8_t)((txCount >> 24) & 0xFF);
    twai_transmit(&tx_msg, pdMS_TO_TICKS(2));
  }

  void transmitSsid() const {
    size_t len = strnlen(ssid, sizeof(ssid) - 1);
    uint8_t totalChunks = (len == 0) ? 1 : (uint8_t)((len + 6) / 7);
    if (totalChunks > 4) totalChunks = 4;

    for (uint8_t chunk = 0; chunk < totalChunks; chunk++) {
      twai_message_t tx_msg = {};
      tx_msg.identifier = makeJ1939Id(6, PGN_GW_SSID, SOURCE_ADDR_GATEWAY);
      tx_msg.extd = 1;
      tx_msg.rtr = 0;
      tx_msg.data_length_code = 8;
      tx_msg.data[0] = (uint8_t)((totalChunks << 4) | (chunk & 0x0F));
      for (uint8_t j = 0; j < 7; j++) {
        size_t idx = (size_t)chunk * 7 + j;
        tx_msg.data[1 + j] = (idx < len) ? (uint8_t)ssid[idx] : 0;
      }
      twai_transmit(&tx_msg, pdMS_TO_TICKS(2));
      if (chunk + 1 < totalChunks) {
        vTaskDelay(pdMS_TO_TICKS(2));
      }
    }
  }
};

QueueHandle_t telemetryQueue;
QueueHandle_t canRawQueue;
volatile uint32_t totalTelemetrySent = 0;

portMUX_TYPE gwStatusMux = portMUX_INITIALIZER_UNLOCKED;
GatewayStatusSnapshot gwStatus = {false, false, -100, {0, 0, 0, 0}, 0, ""};

struct GatewayDiagMetrics {
  uint32_t errCount;
  uint16_t canFps;
  bool canBusOk;
  bool canActive;
  bool apModeActive;
  bool bootDone;
  uint32_t lastPubMs;
  uint32_t lastCanRxMs;
  // State OTA real-time
  bool otaActive;
  bool otaKnownTotal;
  uint8_t otaPercent;
  uint32_t otaBytes;
  bool otaDone;
  bool otaError;
  // State Pop-Up Toast ALERT TX
  uint32_t alertPopupUntilMs;
  uint32_t lastAlertPopupMs;
  uint8_t lastAlertState;
};

GatewayDiagMetrics gwDiag = {
  0, 0, true, false, false, false, 0, 0,
  false, false, 0, 0, false, false,
  0, 0, 1
};

void recordMqttPublishResult(bool success) {
  portENTER_CRITICAL(&gwStatusMux);
  if (success) {
    gwDiag.lastPubMs = millis();
  } else {
    gwDiag.errCount++;
  }
  portEXIT_CRITICAL(&gwStatusMux);
}

void triggerAlertPopup(uint8_t state) {
  uint32_t now = millis();
  portENTER_CRITICAL(&gwStatusMux);
  if (state != gwDiag.lastAlertState || (now - gwDiag.lastAlertPopupMs >= 6000UL)) {
    gwDiag.lastAlertState = state;
    gwDiag.lastAlertPopupMs = now;
    gwDiag.alertPopupUntilMs = now + 1800UL;
  }
  portEXIT_CRITICAL(&gwStatusMux);
}

void resetAlertPopupState(uint8_t state) {
  portENTER_CRITICAL(&gwStatusMux);
  gwDiag.lastAlertState = state;
  portEXIT_CRITICAL(&gwStatusMux);
}

void setOtaStart(bool knownTotal) {
  portENTER_CRITICAL(&gwStatusMux);
  gwDiag.otaActive = true;
  gwDiag.otaKnownTotal = knownTotal;
  gwDiag.otaPercent = 0;
  gwDiag.otaBytes = 0;
  gwDiag.otaDone = false;
  gwDiag.otaError = false;
  portEXIT_CRITICAL(&gwStatusMux);
}

void setOtaProgress(uint8_t percent, uint32_t bytes) {
  portENTER_CRITICAL(&gwStatusMux);
  gwDiag.otaPercent = (percent > 100) ? 100 : percent;
  gwDiag.otaBytes = bytes;
  portEXIT_CRITICAL(&gwStatusMux);
}

void setOtaFinish(bool success) {
  portENTER_CRITICAL(&gwStatusMux);
  gwDiag.otaDone = true;
  gwDiag.otaError = !success;
  if (success) {
    gwDiag.otaPercent = 100;
  }
  portEXIT_CRITICAL(&gwStatusMux);
}

void setApModeActive(bool active) {
  portENTER_CRITICAL(&gwStatusMux);
  gwDiag.apModeActive = active;
  portEXIT_CRITICAL(&gwStatusMux);
}

void setBootDone() {
  portENTER_CRITICAL(&gwStatusMux);
  gwDiag.bootDone = true;
  portEXIT_CRITICAL(&gwStatusMux);
}

void updateCanDiag(uint16_t fps, bool busOk, bool active, uint32_t lastRxMs) {
  portENTER_CRITICAL(&gwStatusMux);
  gwDiag.canFps = fps;
  gwDiag.canBusOk = busOk;
  gwDiag.canActive = active;
  gwDiag.lastCanRxMs = lastRxMs;
  portEXIT_CRITICAL(&gwStatusMux);
}

void updateGatewaySnapshot(bool mqttConn) {
  bool wifiConn = (WiFi.status() == WL_CONNECTED);
  int8_t rssiVal = wifiConn ? (int8_t)constrain(WiFi.RSSI(), -100, 0) : -100;
  IPAddress localIp = wifiConn ? WiFi.localIP() : IPAddress(0, 0, 0, 0);
  String ssidStr = wifiConn ? WiFi.SSID() : String("");

  GatewayStatusSnapshot next = {};
  next.wifiConnected = wifiConn;
  next.mqttConnected = wifiConn && mqttConn;
  next.rssi = rssiVal;
  for (int i = 0; i < 4; i++) {
    next.ip[i] = localIp[i];
  }
  next.txCount = totalTelemetrySent;
  strncpy(next.ssid, ssidStr.c_str(), sizeof(next.ssid) - 1);
  next.ssid[sizeof(next.ssid) - 1] = '\0';

  portENTER_CRITICAL(&gwStatusMux);
  gwStatus = next;
  portEXIT_CRITICAL(&gwStatusMux);
}

bool broadcastGatewayStatus(bool sendNet, bool sendSsid) {
  GatewayStatusSnapshot copy;
  portENTER_CRITICAL(&gwStatusMux);
  copy = gwStatus;
  portEXIT_CRITICAL(&gwStatusMux);

  copy.transmitStat();
  if (sendNet) {
    copy.transmitNet();
  }
  if (sendSsid && copy.wifiConnected) {
    copy.transmitSsid();
  }
  return copy.wifiConnected;
}

// ------------------------------------------------------------------------------
// FUNGSI INISIALISASI & RESET DRIVER TWAI CAN BUS
// ------------------------------------------------------------------------------
void initTWAI() {
  twai_general_config_t g_config = TWAI_GENERAL_CONFIG_DEFAULT(
      (gpio_num_t)CAN_TX_PIN, (gpio_num_t)CAN_RX_PIN, TWAI_MODE_NORMAL);
  g_config.tx_queue_len = 10;
  g_config.rx_queue_len = 20;
  twai_timing_config_t t_config = TWAI_TIMING_CONFIG_500KBITS();
  twai_filter_config_t f_config = TWAI_FILTER_CONFIG_ACCEPT_ALL();

  twai_driver_install(&g_config, &t_config, &f_config);
  twai_start();
}

bool isCanTxHealthy() {
  twai_status_info_t status;
  if (twai_get_status_info(&status) != ESP_OK) return false;
  return (status.state == TWAI_STATE_RUNNING) &&
         (status.tx_error_counter <= 32) &&
         (status.rx_error_counter <= 32) &&
         (status.msgs_to_tx <= 2);
}

// ------------------------------------------------------------------------------
// AUTONOMOUS REQUEST PGN SAE J1939 (FALLBACK JIKA NODE 2 TIDAK AKTIF)
// ------------------------------------------------------------------------------
void requestJ1939PGN(uint32_t targetPgn) {
  twai_message_t tx_msg = {};
  tx_msg.identifier = makeJ1939Id(6, PGN_REQUEST, SOURCE_ADDR_GATEWAY);
  tx_msg.extd = 1;
  tx_msg.rtr = 0;
  tx_msg.data_length_code = 8;
  tx_msg.data[0] = (uint8_t)(targetPgn & 0xFF);
  tx_msg.data[1] = (uint8_t)((targetPgn >> 8) & 0xFF);
  tx_msg.data[2] = (uint8_t)((targetPgn >> 16) & 0xFF);
  for (int i = 3; i < 8; i++) {
    tx_msg.data[i] = 0xFF;
  }
  twai_transmit(&tx_msg, pdMS_TO_TICKS(5));
}

// ------------------------------------------------------------------------------
// EVALUASI KONDISI PARAMETER TELEMETRI
// ------------------------------------------------------------------------------
uint8_t getNormalState(int val, int warn_val, int alarm_val) {
  if (val >= alarm_val) return 3;
  if (val >= warn_val)  return 2;
  return 1;
}

uint8_t getTempState(int val, int cold_val, int warn_val, int alarm_val) {
  if (val >= alarm_val) return 3;
  if (val >= warn_val)  return 2;
  if (val < cold_val)   return 0;
  return 1;
}

uint8_t getVoltState(float val) {
  if (val < 18.0f || val >= 32.0f) return 3;
  if (val <= 22.9f || val > 28.5f) return 2;
  return 1;
}

// ------------------------------------------------------------------------------
// FUNGSI KONEKSI MQTT DENGAN LAST WILL AND TESTAMENT (LWT)
// ------------------------------------------------------------------------------
void connectMQTT() {
  Serial.printf("[MQTT] Menghubungkan ke %s:%d (clientId=%s)\n",
                mqtt_host, mqtt_port, mqtt_client_id);

  // Pasang Last Will and Testament (LWT) pada topik status (QoS 1, Retained true)
  mqttClient.setWill(TOPIC_STATUS,
                     "{\"status\":\"offline\",\"device\":\"CAT950L-Gateway\"}",
                     true, 1);

  updateGatewaySnapshot(false);
  unsigned long lastWifiReconnect = 0;
  unsigned long retryBackoffMs = 2000;
  constexpr unsigned long MAX_RETRY_BACKOFF_MS = 15000;

  while (true) {
    if (WiFi.status() == WL_CONNECTED) {
      netClient.stop(); // Bersihkan socket TCP lama sebelum retry
      if (mqttClient.connect(mqtt_client_id, mqtt_user, mqtt_pass)) {
        break;
      }
      Serial.printf("[MQTT] Gagal connect (err=%d, rc=%d), retry %lus...\n",
                    (int)mqttClient.lastError(), (int)mqttClient.returnCode(),
                    (unsigned long)(retryBackoffMs / 1000UL));
    } else {
      unsigned long nowRetry = millis();
      if (nowRetry - lastWifiReconnect >= 15000) {
        lastWifiReconnect = nowRetry;
        WiFi.reconnect();
      }
    }

    digitalWrite(PIN_STATUS_LED, !digitalRead(PIN_STATUS_LED)); // Kedip saat mencoba konek
    updateGatewaySnapshot(false);

    // Exponential backoff antar retry (2s -> 4s -> 8s -> 15s) agar tidak spam burst RF Wi-Fi
    unsigned long waitSteps = retryBackoffMs / 100UL;
    for (unsigned long i = 0; i < waitSteps; i++) {
      if (otaInitialized) {
        ArduinoOTA.handle();
        otaServer.handleClient();
      }
      vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (retryBackoffMs < MAX_RETRY_BACKOFF_MS) {
      retryBackoffMs = (retryBackoffMs * 2UL > MAX_RETRY_BACKOFF_MS)
                           ? MAX_RETRY_BACKOFF_MS
                           : (retryBackoffMs * 2UL);
    }
  }

  Serial.println("[MQTT] Terhubung Berhasil ke EMQX Broker!");
  digitalWrite(PIN_STATUS_LED, HIGH); // LED solid menandakan online

  // Publikasikan status ONLINE dengan QoS 1 & Retained true
  mqttClient.publish(TOPIC_STATUS,
                     "{\"status\":\"online\",\"device\":\"CAT950L-Gateway\"}",
                     true, 1);
  updateGatewaySnapshot(true);
}

// ------------------------------------------------------------------------------
// INISIALISASI SISTEM WIFI OTA (ARDUINOTA & WEB OTA)
// ------------------------------------------------------------------------------
void setupOTA() {
  if (MDNS.begin(ota_hostname)) {
    Serial.printf("[OTA] mDNS responder aktif: http://%s.local\n", ota_hostname);
  }

  // Konfigurasi ArduinoOTA (Port default 3232)
  ArduinoOTA.setHostname(ota_hostname);

  ArduinoOTA.onStart([]() {
    digitalWrite(PIN_STATUS_LED, LOW);
    setOtaStart(true);
    String type = (ArduinoOTA.getCommand() == U_FLASH) ? "sketch/firmware" : "filesystem";
    Serial.println("\n[ArduinoOTA] Mulai flashing " + type + "...");
  });

  ArduinoOTA.onEnd([]() {
    setOtaFinish(true);
    Serial.println("\n[ArduinoOTA] Selesai! Me-restart ESP32...");
  });

  ArduinoOTA.onProgress([](unsigned int progress, unsigned int total) {
    uint8_t pct = (total > 0) ? (uint8_t)((progress * 100UL) / total) : 0;
    setOtaProgress(pct, progress);
    Serial.printf("[ArduinoOTA] Progres: %u%%\r", (unsigned int)pct);
  });

  ArduinoOTA.onError([](ota_error_t error) {
    setOtaFinish(false);
    Serial.printf("[ArduinoOTA] Error[%u]: ", error);
    if (error == OTA_AUTH_ERROR) Serial.println("Auth Gagal");
    else if (error == OTA_BEGIN_ERROR) Serial.println("Begin Gagal");
    else if (error == OTA_CONNECT_ERROR) Serial.println("Connect Gagal");
    else if (error == OTA_RECEIVE_ERROR) Serial.println("Receive Gagal");
    else if (error == OTA_END_ERROR) Serial.println("End Gagal");
  });

  ArduinoOTA.begin();

  // Konfigurasi Web OTA Dashboard (Port 80 via Browser)
  otaServer.on("/", HTTP_GET, []() {
    GatewayStatusSnapshot snap;
    GatewayDiagMetrics diag;
    portENTER_CRITICAL(&gwStatusMux);
    snap = gwStatus;
    diag = gwDiag;
    portEXIT_CRITICAL(&gwStatusMux);

    uint32_t upSec = millis() / 1000UL;
    char upBuf[16];
    snprintf(upBuf, sizeof(upBuf), "%02lu:%02lu:%02lu",
             (unsigned long)((upSec / 3600UL) % 100UL),
             (unsigned long)((upSec % 3600UL) / 60UL),
             (unsigned long)(upSec % 60UL));

    uint32_t freeKb = ESP.getFreeHeap() / 1024UL;
    const char *canStatus = diag.canBusOk ? (diag.canActive ? "BUS-OK" : "IDLE") : "BUS-OFF";
    const char *mqttStatus = snap.mqttConnected ? "ONLINE" : "OFFLINE";

    otaServer.sendHeader("Connection", "close");
    String html = "<!DOCTYPE html><html><head><meta charset='utf-8'><title>CAT 950L Node 3 OTA</title>"
                  "<meta name='viewport' content='width=device-width, initial-scale=1'>"
                  "<style>"
                  "body{font-family:Segoe UI,Roboto,sans-serif;background:#121212;color:#eee;text-align:center;padding:20px;margin:0;}"
                  ".card{background:#1e1e1e;max-width:440px;margin:28px auto;padding:26px;border-radius:12px;border:1px solid #333;box-shadow:0 8px 24px rgba(0,0,0,0.5);}"
                  "h2{color:#FFCD00;margin-top:0;font-size:21px;letter-spacing:0.5px;}"
                  "p{color:#aaa;font-size:13px;line-height:1.45;margin:8px 0;}"
                  ".badge{background:#2a2a2a;padding:6px 12px;border-radius:6px;display:inline-block;color:#FFCD00;font-family:monospace;font-size:12px;border:1px solid #444;}"
                  ".grid{display:grid;grid-template-columns:1fr 1fr;gap:8px;margin:16px 0;text-align:left;}"
                  ".stat{background:#161616;border:1px solid #2e2e2e;border-radius:8px;padding:8px 10px;}"
                  ".stat small{display:block;color:#888;font-size:11px;text-transform:uppercase;letter-spacing:0.4px;}"
                  ".stat strong{display:block;color:#f3f3f3;font-family:monospace;font-size:13px;margin-top:2px;}"
                  ".ok{color:#4ade80 !important;}.err{color:#f87171 !important;}"
                  "input[type=file]{margin:16px 0;width:100%;color:#ccc;font-size:13px;}"
                  ".btn{border:none;padding:12px 20px;border-radius:6px;font-weight:bold;cursor:pointer;font-size:14px;width:100%;transition:0.2s;}"
                  ".btn-primary{background:#FFCD00;color:#121212;}.btn-primary:hover{background:#e5b800;}"
                  ".btn-danger{background:#2b1919;color:#f87171;border:1px solid #7f1d1d;margin-top:12px;}.btn-danger:hover{background:#3d1f1f;}"
                  "</style></head><body><div class='card'>"
                  "<h2>CAT 950L FIRMWARE UPDATE</h2>"
                  "<p><span class='badge'>Node 3: IoT Gateway CAN-to-MQTT</span></p>"
                  "<p>IP: " + WiFi.localIP().toString() + " &middot; CAN 500 kbps</p>"
                  "<div class='grid'>"
                  "<div class='stat'><small>Uptime</small><strong id='st-up'>" + String(upBuf) + "</strong></div>"
                  "<div class='stat'><small>Wi-Fi RSSI</small><strong id='st-rssi'>" + String((int)snap.rssi) + " dBm</strong></div>"
                  "<div class='stat'><small>Free Heap</small><strong id='st-heap'>" + String((unsigned long)freeKb) + " KB</strong></div>"
                  "<div class='stat'><small>CAN Bus</small><strong id='st-can' class='" + String(diag.canBusOk ? "ok" : "err") + "'>" + String(diag.canFps) + " fps (" + String(canStatus) + ")</strong></div>"
                  "<div class='stat'><small>MQTT EMQX</small><strong id='st-mqtt' class='" + String(snap.mqttConnected ? "ok" : "err") + "'>" + String(mqttStatus) + "</strong></div>"
                  "<div class='stat'><small>Publish / Err</small><strong id='st-pub'>" + String((unsigned long)snap.txCount) + " / " + String((unsigned long)diag.errCount) + "</strong></div>"
                  "</div>"
                  "<form id='ota-form' method='POST' action='/update' enctype='multipart/form-data'>"
                  "<input type='file' name='update' accept='.bin' required>"
                  "<input class='btn btn-primary' type='submit' value='Flash Firmware (.bin)'>"
                  "</form>"
                  "<form method='POST' action='/reboot' onsubmit=\"return confirm('Restart ESP32 Node 3 sekarang?');\">"
                  "<button class='btn btn-danger' type='submit'>Reboot ESP32</button>"
                  "</form></div>"
                  "<script>"
                  "let busy=false;"
                  "async function pollStatus(){"
                  "if(busy)return;"
                  "try{"
                  "const r=await fetch('/status',{cache:'no-store'});"
                  "if(!r.ok)return;"
                  "const d=await r.json();"
                  "document.getElementById('st-up').textContent=d.uptime;"
                  "document.getElementById('st-rssi').textContent=d.rssi+' dBm';"
                  "document.getElementById('st-heap').textContent=d.heapKb+' KB';"
                  "const c=document.getElementById('st-can');"
                  "c.textContent=d.canFps+' fps ('+d.canStatus+')';"
                  "c.className=d.canOk?'ok':'err';"
                  "const m=document.getElementById('st-mqtt');"
                  "m.textContent=d.mqttOk?'ONLINE':'OFFLINE';"
                  "m.className=d.mqttOk?'ok':'err';"
                  "document.getElementById('st-pub').textContent=d.pub+' / '+d.err;"
                  "}catch(e){}"
                  "}"
                  "const t=setInterval(pollStatus,1000);"
                  "document.getElementById('ota-form').addEventListener('submit',()=>{busy=true;clearInterval(t);});"
                  "</script></body></html>";
    otaServer.send(200, "text/html", html);
  });

  otaServer.on("/status", HTTP_GET, []() {
    GatewayStatusSnapshot snap;
    GatewayDiagMetrics diag;
    portENTER_CRITICAL(&gwStatusMux);
    snap = gwStatus;
    diag = gwDiag;
    portEXIT_CRITICAL(&gwStatusMux);

    uint32_t upSec = millis() / 1000UL;
    char upBuf[16];
    snprintf(upBuf, sizeof(upBuf), "%02lu:%02lu:%02lu",
             (unsigned long)((upSec / 3600UL) % 100UL),
             (unsigned long)((upSec % 3600UL) / 60UL),
             (unsigned long)(upSec % 60UL));

    uint32_t freeKb = ESP.getFreeHeap() / 1024UL;
    const char *canStatus = diag.canBusOk ? (diag.canActive ? "BUS-OK" : "IDLE") : "BUS-OFF";

    char jsonBuf[220];
    snprintf(jsonBuf, sizeof(jsonBuf),
             "{\"uptime\":\"%s\",\"rssi\":%d,\"heapKb\":%lu,\"canFps\":%u,\"canOk\":%s,\"canStatus\":\"%s\",\"mqttOk\":%s,\"pub\":%lu,\"err\":%lu}",
             upBuf, (int)snap.rssi, (unsigned long)freeKb, (unsigned int)diag.canFps,
             diag.canBusOk ? "true" : "false", canStatus,
             snap.mqttConnected ? "true" : "false",
             (unsigned long)snap.txCount, (unsigned long)diag.errCount);

    otaServer.sendHeader("Cache-Control", "no-store");
    otaServer.sendHeader("Connection", "close");
    otaServer.send(200, "application/json", jsonBuf);
  });

  otaServer.on("/reboot", HTTP_POST, []() {
    otaServer.sendHeader("Connection", "close");
    otaServer.send(200, "text/html",
                   "<!DOCTYPE html><html><head><meta charset='utf-8'><meta http-equiv='refresh' content='6;url=/'>"
                   "<style>body{font-family:Segoe UI,sans-serif;background:#121212;color:#FFCD00;text-align:center;padding:60px;}</style></head>"
                   "<body><h3>Me-restart ESP32 Node 3...</h3><p style='color:#aaa'>Halaman akan memuat ulang otomatis dalam 6 detik.</p></body></html>");
    Serial.println("[WebOTA] Perintah reboot diterima via web. Me-restart ESP32...");
    delay(500);
    ESP.restart();
  });

  otaServer.on("/update", HTTP_POST, []() {
    otaServer.sendHeader("Connection", "close");
    otaServer.send(200, "text/plain", (Update.hasError()) ? "UPDATE GAGAL!" : "UPDATE BERHASIL! Me-restart ESP32...");
    delay(1000);
    ESP.restart();
  }, []() {
    HTTPUpload& upload = otaServer.upload();
    if (upload.status == UPLOAD_FILE_START) {
      Serial.printf("[WebOTA] Update file: %s\n", upload.filename.c_str());
      digitalWrite(PIN_STATUS_LED, LOW);
      setOtaStart(false);
      if (!Update.begin(UPDATE_SIZE_UNKNOWN)) {
        setOtaFinish(false);
        Update.printError(Serial);
      }
    } else if (upload.status == UPLOAD_FILE_WRITE) {
      if (Update.write(upload.buf, upload.currentSize) != upload.currentSize) {
        setOtaFinish(false);
        Update.printError(Serial);
      } else {
        setOtaProgress(0, upload.totalSize + upload.currentSize);
      }
    } else if (upload.status == UPLOAD_FILE_END) {
      if (Update.end(true)) {
        setOtaFinish(true);
        Serial.printf("[WebOTA] Update Selesai: %u bytes. Restarting...\n", upload.totalSize);
      } else {
        setOtaFinish(false);
        Update.printError(Serial);
      }
    }
  });

  otaServer.begin();
  MDNS.addService("http", "tcp", 80);
  Serial.println("[OTA] ArduinoOTA & Web OTA Server Siap!");
  Serial.printf("[OTA] Akses Web OTA: http://%s.local atau http://%s\n", ota_hostname, WiFi.localIP().toString().c_str());
}

// ------------------------------------------------------------------------------
// TASK CORE 0: WIFI MANAGER & MQTT NETWORK ENGINE (PRIORITAS TINGGI)
// ------------------------------------------------------------------------------
void mqttNetworkTask(void *pvParameters) {
  // Pastikan mode Wi-Fi aktif sebagai Station (STA) & batasi TX power agar rail 3.3V CAN stabil
  WiFi.mode(WIFI_STA);
  WiFi.setTxPower(WIFI_POWER_15dBm);

  // Inisialisasi WiFiManager (Captive Portal jika belum ada WiFi tersimpan)
  WiFiManager wm;

  // 1. Fitur Reset: Tahan tombol BOOT (GPIO 0) saat menyalakan ESP32 jika ingin menghapus Wi-Fi lama
  pinMode(0, INPUT_PULLUP);
  if (digitalRead(0) == LOW) {
    Serial.println("\n[WIFI] Tombol BOOT terdeteksi! Menghapus memori Wi-Fi lama...");
    wm.resetSettings();
    delay(500);
  }

  // 2. Set batas waktu: Jika Wi-Fi lama tidak terhubung dalam 8 detik, LANGSUNG buka Hotspot!
  wm.setConnectTimeout(8);
  wm.setConfigPortalTimeout(180); // Timeout 3 menit jika portal tidak diisi

  // 3. Callback saat ESP32 membuka Hotspot Konfigurasi sementara
  wm.setAPCallback([](WiFiManager *myWiFiManager) {
    setApModeActive(true);
    Serial.println("\n=======================================================");
    Serial.println("  [WIFI] Wi-Fi lama tidak ditemukan / Sinyal tidak terjangkau.");
    Serial.println("  [WIFI] Hotspot Konfigurasi Sementara KINI AKTIF!");
    Serial.println("  -----------------------------------------------------");
    Serial.println("  >> 1. Buka HP Anda, cari & hubungkan ke Wi-Fi : \"CAT950L-Gateway-AP\"");
    Serial.println("  >> 2. Hotspot ini TERBUKA (Tanpa Password).");
    Serial.println("  >> 3. Buka browser dan akses alamat           : http://192.168.4.1");
    Serial.println("  >> 4. Klik 'Configure WiFi', pilih Wi-Fi Anda & masukkan Password.");
    Serial.println("=======================================================\n");
  });

  // 4. Callback saat kredensial Wi-Fi baru selesai disimpan
  wm.setSaveConfigCallback([]() {
    Serial.println("\n[WIFI] Kredensial baru diterima! Menyimpan ke Flash ESP32 & menghubungkan...");
  });

  // 5. Jalankan AutoConnect tanpa password AP agar langsung bisa diklik di HP
  Serial.println("[WIFI] Memeriksa koneksi Wi-Fi tersimpan (timeout 8 detik)...");
  if (!wm.autoConnect("CAT950L-Gateway-AP")) {
    Serial.println("[WIFI] Gagal terhubung ke Wi-Fi dan waktu portal habis (timeout). Me-restart ESP32...");
    ESP.restart();
  }
  setApModeActive(false);
  WiFi.setTxPower(WIFI_POWER_15dBm);

  // Cetak laporan lengkap status Wi-Fi ke Serial Monitor
  Serial.println("\n=======================================================");
  Serial.println("  [WIFI] STATUS: BERHASIL TERHUBUNG KE WI-FI ANDA!");
  Serial.println("  -----------------------------------------------------");
  Serial.printf ("  Nama Wi-Fi (SSID) : %s\n", WiFi.SSID().c_str());
  Serial.printf ("  IP Address ESP32  : %s\n", WiFi.localIP().toString().c_str());
  Serial.printf ("  Subnet Mask       : %s\n", WiFi.subnetMask().toString().c_str());
  Serial.printf ("  Gateway Router IP : %s\n", WiFi.gatewayIP().toString().c_str());
  Serial.printf ("  Kekuatan Sinyal   : %d dBm\n", WiFi.RSSI());
  Serial.println("=======================================================");

  // Inisialisasi Sistem OTA setelah WiFi Terkoneksi
  setupOTA();
  otaInitialized = true;
  updateGatewaySnapshot(false);

  // Konfigurasi Klien MQTT.h dengan Client ID unik berbasis MAC & timeout 5 detik
  uint64_t chipMac = ESP.getEfuseMac();
  snprintf(mqtt_client_id, sizeof(mqtt_client_id), "ESP32_CAT950L_%06lX",
           (unsigned long)((chipMac >> 24) & 0xFFFFFFUL));
  netClient.setTimeout(5);
  mqttClient.begin(mqtt_host, mqtt_port, netClient);
  mqttClient.setOptions(15, true, 5000);

  connectMQTT();
  setBootDone();

  IngestedTelemetry packet;
  CanRawBatch canRawPacket;
  unsigned long lastSnapshotRefresh = 0;

  while (true) {
    unsigned long nowNet = millis();

    // Pertahankan loop MQTT
    mqttClient.loop();

    // Penanganan Sistem WiFi OTA (ArduinoOTA & Web OTA)
    if (otaInitialized) {
      ArduinoOTA.handle();
      otaServer.handleClient();
    }

    // Auto-reconnect jika koneksi terputus
    if (!mqttClient.connected()) {
      Serial.println("[MQTT] Terputus! Melakukan rekoneksi...");
      digitalWrite(PIN_STATUS_LED, LOW);
      updateGatewaySnapshot(false);
      connectMQTT();
  setBootDone();
    }

    // Ambil paket telemetri TERBARU dari antrean Core 1 (kuras paket lama jika ada antrean)
    if (xQueueReceive(telemetryQueue, &packet, pdMS_TO_TICKS(10)) == pdTRUE) {
      IngestedTelemetry newerPacket;
      while (xQueueReceive(telemetryQueue, &newerPacket, 0) == pdTRUE) {
        packet = newerPacket;
      }

      // 1. Publikasikan data telemetri berkala dengan JAMINAN QOS 1
      bool pubSuccess = mqttClient.publish(TOPIC_TELEMETRY, packet.jsonString, false, 1);

      if (pubSuccess) {
        totalTelemetrySent++;
        recordMqttPublishResult(true);
        updateGatewaySnapshot(true);
        Serial.printf("[MQTT QoS 1] Telemetri terkirim (%lu): %s\n",
                      (unsigned long)totalTelemetrySent, packet.jsonString);
      } else {
        recordMqttPublishResult(false);
        Serial.println("[MQTT QoS 1] Gagal mem-publish telemetri.");
      }

      // 2. Jika status mesin adalah WARNING (2) atau ALARM FAILURE (3), kirim ke topik alert
      if (packet.state == 2 || packet.state == 3) {
        char alertMsg[320];
        snprintf(alertMsg, sizeof(alertMsg),
                 "{\"event\":\"%s\",\"raw\":%s,\"ts\":%lu}",
                 (packet.state == 3) ? "CRITICAL_ALARM" : "WARNING_ALERT",
                 packet.jsonString, millis());

        if (mqttClient.publish(TOPIC_ALERTS, alertMsg, false, 1)) {
          triggerAlertPopup(packet.state);
        }
        Serial.printf("[MQTT QoS 1 ALERT] Alert Terkirim: %s\n", alertMsg);
      } else {
        resetAlertPopupState(packet.state);
      }
    }

    // Kirim batch frame CAN mentah (QoS 0 non-blocking, tiap ~2 detik) untuk menu Log Data CAN
    if (canRawQueue != nullptr && xQueueReceive(canRawQueue, &canRawPacket, 0) == pdTRUE) {
      CanRawBatch newerRaw;
      while (xQueueReceive(canRawQueue, &newerRaw, 0) == pdTRUE) {
        canRawPacket = newerRaw;
      }
      mqttClient.publish(TOPIC_CANRAW, canRawPacket.jsonString, false, 0);
    }

    if (nowNet - lastSnapshotRefresh >= 250) {
      lastSnapshotRefresh = nowNet;
      updateGatewaySnapshot(mqttClient.connected());
    }

    vTaskDelay(pdMS_TO_TICKS(5));
  }
}

// ------------------------------------------------------------------------------
// TASK CORE 1: TWAI CAN BUS INGESTION DARI CAN_H & CAN_L (SN65HVD230)
// ------------------------------------------------------------------------------
void canIngestionTask(void *pvParameters) {
  const uint32_t j1939Pgns[6] = {PGN_EEC1, PGN_EEC2, PGN_ET1, PGN_IC1, PGN_CCVS, PGN_VEP1};
  uint8_t pgnIndex = 0;

  uint16_t cur_rpm = 0;
  uint8_t cur_load = 0;
  uint8_t cur_temp = 0;
  uint8_t cur_map = 0;
  uint8_t cur_speed = 0;
  float cur_volt = 0.0f;

  bool hasReceivedCan = false;
  unsigned long lastCanRxTime = 0;
  unsigned long lastRealCanRxTime = 0;
  unsigned long lastForwardTime = 0;
  unsigned long lastCanRawPublish = 0;

  // Snapshot frame CAN mentah 6 parameter untuk topik cat950l/canraw
  uint32_t rawCanId[6] = {0};
  uint8_t  rawCanDlc[6] = {0};
  uint8_t  rawCanData[6][8] = {{0}};
  bool     rawCanValid[6] = {false};
  bool     rawCanIsIso = false;
  static const char *const PARAM_KEYS[6] = {"RPM", "LOAD", "TEMP", "MAP", "SPD", "VOLT"};
  static const char *const SAE_CODES[6]  = {"61444", "61443", "65262", "65270", "65265", "65271"};
  static const char *const ISO_CODES[6]  = {"0x0C", "0x04", "0x05", "0x0B", "0x0D", "0x42"};
  unsigned long lastRequestTime = 0;
  unsigned long lastWatchdogCheck = 0;
  unsigned long lastRecoveryAttempt = 0;
  unsigned long lastGwStatTx = 0;
  unsigned long lastGwNetTx = 0;
  unsigned long lastGwSsidTx = 0;
  bool ssidSentOnConnect = false;
  uint16_t canRxFrameWindow = 0;
  uint16_t currentCanFps = 0;
  bool currentCanBusOk = true;
  unsigned long lastFpsCalcTime = millis();

  while (true) {
    unsigned long now = millis();

    // 1. Terima dan decode frame SAE J1939 (29-bit) & ISO 15765-4 OBD-II (11-bit)
    twai_message_t rx_msg;
    while (twai_receive(&rx_msg, 0) == ESP_OK) {
      if (!rx_msg.extd) {
        if (rx_msg.identifier == ISO_OBD_RESP_ECU_ID &&
            rx_msg.data_length_code >= 4 &&
            rx_msg.data[1] == ISO_SVC_CURRENT_RESP) {
          int8_t isoSlot = -1;
          switch (rx_msg.data[2]) {
            case 0x0C: { // RPM: ((A*256)+B)/4
              if (rx_msg.data_length_code < 5) break;
              uint16_t raw_rpm = ((uint16_t)rx_msg.data[3] << 8) | rx_msg.data[4];
              cur_rpm = raw_rpm / 4;
              isoSlot = 0;
              break;
            }
            case 0x04: { // Engine Load: A*100/255
              uint8_t load = (uint8_t)(((uint16_t)rx_msg.data[3] * 100U + 127U) / 255U);
              cur_load = (load > 100) ? 100 : load;
              isoSlot = 1;
              break;
            }
            case 0x05: { // Coolant Temp: A - 40
              cur_temp = (rx_msg.data[3] >= 40) ? (rx_msg.data[3] - 40) : 0;
              isoSlot = 2;
              break;
            }
            case 0x0B: { // MAP Boost: A kPa
              cur_map = rx_msg.data[3];
              isoSlot = 3;
              break;
            }
            case 0x0D: { // Vehicle Speed: A km/h
              cur_speed = rx_msg.data[3];
              isoSlot = 4;
              break;
            }
            case 0x42: { // System Voltage: ((A*256)+B)/1000 V
              if (rx_msg.data_length_code < 5) break;
              uint16_t mv = ((uint16_t)rx_msg.data[3] << 8) | rx_msg.data[4];
              cur_volt = mv / 1000.0f;
              isoSlot = 5;
              break;
            }
            default:
              break;
          }
          if (isoSlot >= 0) {
            if (!rawCanIsIso) {
              memset(rawCanValid, 0, sizeof(rawCanValid));
              rawCanIsIso = true;
            }
            rawCanId[isoSlot] = rx_msg.identifier;
            rawCanDlc[isoSlot] = (rx_msg.data_length_code > 8) ? 8 : rx_msg.data_length_code;
            memcpy(rawCanData[isoSlot], rx_msg.data, 8);
            rawCanValid[isoSlot] = true;

            hasReceivedCan = true;
            lastCanRxTime = now;
            canRxFrameWindow++;
            lastRealCanRxTime = now;
            if (!currentCanBusOk) {
              currentCanBusOk = true;
              updateCanDiag(currentCanFps, true, true, lastRealCanRxTime);
            }
          }
        }
        continue;
      }

      uint32_t pgn = (rx_msg.identifier >> 8) & 0x3FFFF;
      uint8_t pf = (rx_msg.identifier >> 16) & 0xFF;
      if (pf < 240) {
        pgn &= 0x3FF00;
      }

      if (pgn == PGN_REQUEST && rx_msg.data_length_code >= 3) {
        uint32_t reqPgn = (uint32_t)rx_msg.data[0] |
                          ((uint32_t)rx_msg.data[1] << 8) |
                          ((uint32_t)rx_msg.data[2] << 16);
        if (reqPgn == PGN_GW_STAT || reqPgn == PGN_GW_NET || reqPgn == PGN_GW_SSID) {
          if (isCanTxHealthy()) {
            broadcastGatewayStatus(true, true);
          }
        }
        continue;
      }

      if (rx_msg.data_length_code >= 8) {
        int8_t saeSlot = -1;
        switch (pgn) {
          case PGN_EEC1: { // 61444 (0xF004) - Engine Speed (SPN 190: 0.125 rpm/bit)
            uint16_t raw_j_rpm = (uint16_t)rx_msg.data[3] | ((uint16_t)rx_msg.data[4] << 8);
            cur_rpm = raw_j_rpm / 8;
            saeSlot = 0;
            break;
          }
          case PGN_EEC2: { // 61443 (0xF003) - Engine Load (SPN 92: 1 %/bit)
            cur_load = (rx_msg.data[2] > 100) ? 100 : rx_msg.data[2];
            saeSlot = 1;
            break;
          }
          case PGN_ET1: { // 65262 (0xFEEE) - Coolant Temp (SPN 110: 1 C/bit, offset -40 C)
            cur_temp = (rx_msg.data[0] >= 40) ? (rx_msg.data[0] - 40) : 0;
            saeSlot = 2;
            break;
          }
          case PGN_IC1: { // 65270 (0xFEF6) - MAP Boost (SPN 102: 2 kPa/bit)
            uint16_t boost_kpa = (uint16_t)rx_msg.data[1] * 2;
            cur_map = (boost_kpa > 255) ? 255 : (uint8_t)boost_kpa;
            saeSlot = 3;
            break;
          }
          case PGN_CCVS: { // 65265 (0xFEF1) - Vehicle Speed (SPN 84: 1/256 km/h/bit)
            uint16_t raw_spd = (uint16_t)rx_msg.data[1] | ((uint16_t)rx_msg.data[2] << 8);
            cur_speed = raw_spd / 256;
            saeSlot = 4;
            break;
          }
          case PGN_VEP1: { // 65271 (0xFEF7) - System Voltage (SPN 168: 0.05 V/bit)
            uint16_t raw_v = (uint16_t)rx_msg.data[4] | ((uint16_t)rx_msg.data[5] << 8);
            cur_volt = raw_v * 0.05f;
            saeSlot = 5;
            break;
          }
          default:
            break;
        }
        if (saeSlot >= 0) {
          if (rawCanIsIso) {
            memset(rawCanValid, 0, sizeof(rawCanValid));
            rawCanIsIso = false;
          }
          rawCanId[saeSlot] = rx_msg.identifier;
          rawCanDlc[saeSlot] = (rx_msg.data_length_code > 8) ? 8 : rx_msg.data_length_code;
          memcpy(rawCanData[saeSlot], rx_msg.data, 8);
          rawCanValid[saeSlot] = true;

          hasReceivedCan = true;
          lastCanRxTime = now;
          canRxFrameWindow++;
          lastRealCanRxTime = now;
          if (!currentCanBusOk) {
            currentCanBusOk = true;
            updateCanDiag(currentCanFps, true, true, lastRealCanRxTime);
          }
        }
      }
    }

    // 1b. Siarkan status IoT Gateway Node 3 ke Node 2 Display via bus CAN (hanya saat bus sehat)
    if (now - lastGwStatTx >= 1000) {
      lastGwStatTx = now;
      if (isCanTxHealthy()) {
        bool sendNet = (now - lastGwNetTx >= 2000);
        bool sendSsid = (!ssidSentOnConnect) || (now - lastGwSsidTx >= 3000);
        bool wifiUp = broadcastGatewayStatus(sendNet, sendSsid);
        if (sendNet) lastGwNetTx = now;
        if (wifiUp && sendSsid) {
          lastGwSsidTx = now;
          ssidSentOnConnect = true;
        } else if (!wifiUp) {
          ssidSentOnConnect = false;
        }
      }
    }

    // 2. Autonomous Polling: Hanya aktif jika Node 2 benar-benar tidak mengirim request (> 1.5 detik)
    //    dan bus CAN dalam kondisi sehat agar tidak bentrok dengan polling Node 2
    if ((now - lastCanRxTime > 1500) && (now - lastRequestTime >= 100) && isCanTxHealthy()) {
      requestJ1939PGN(j1939Pgns[pgnIndex]);
      pgnIndex = (pgnIndex + 1) % 6;
      lastRequestTime = now;
    }

    // 3. Kemas telemetri JSON secara periodik (setiap 200 ms jika ada data CAN)
    if (hasReceivedCan && (now - lastForwardTime >= 200)) {
      lastForwardTime = now;

      uint8_t st_rpm   = getNormalState(cur_rpm, 2200, 2400);
      uint8_t st_load  = getNormalState(cur_load, 95, 100);
      uint8_t st_temp  = getTempState(cur_temp, 71, 105, 108);
      uint8_t st_map   = getNormalState(cur_map, 165, 200);
      uint8_t st_speed = getNormalState(cur_speed, 39, 42);
      uint8_t st_volt  = getVoltState(cur_volt);

      bool alarm_red = (st_rpm == 3 || st_load == 3 || st_temp == 3 ||
                        st_map == 3 || st_speed == 3 || st_volt == 3);
      bool warning_orange = (!alarm_red) && (st_rpm == 2 || st_load == 2 ||
                             st_temp == 2 || st_map == 2 || st_speed == 2 || st_volt == 2);

      uint8_t globalState = 1;
      if (alarm_red) {
        globalState = 3;
      } else if (warning_orange) {
        globalState = 2;
      } else if (st_temp == 0) {
        globalState = 0;
      }

      IngestedTelemetry item;
      snprintf(item.jsonString, sizeof(item.jsonString),
               "{\"rpm\":%d,\"load\":%d,\"temp\":%d,\"map\":%d,\"spd\":%d,\"volt\":%.1f,\"st\":%d}",
               cur_rpm, cur_load, cur_temp, cur_map, cur_speed, cur_volt, globalState);
      item.state = globalState;

      // Masukkan ke Queue untuk dikirim oleh Core 0 via MQTT QoS 1
      if (xQueueSend(telemetryQueue, &item, 0) != pdTRUE) {
        IngestedTelemetry dropped;
        xQueueReceive(telemetryQueue, &dropped, 0); // Buang data terlama
        xQueueSend(telemetryQueue, &item, 0);       // Masukkan data terbaru
      }
    }

    // 3b. Kemas batch frame CAN mentah 6 parameter setiap 2 detik (untuk menu Log Data CAN)
    if (hasReceivedCan && canRawQueue != nullptr && (now - lastCanRawPublish >= 2000)) {
      lastCanRawPublish = now;
      CanRawBatch batch;
      int pos = snprintf(batch.jsonString, sizeof(batch.jsonString),
                         "{\"proto\":\"%s\",\"f\":[", rawCanIsIso ? "ISO" : "SAE");
      bool first = true;
      for (int i = 0; i < 6; i++) {
        if (!rawCanValid[i]) continue;
        char idStr[14];
        if (rawCanIsIso) {
          snprintf(idStr, sizeof(idStr), "0x%03lX", (unsigned long)rawCanId[i]);
        } else {
          snprintf(idStr, sizeof(idStr), "0x%08lX", (unsigned long)rawCanId[i]);
        }
        int written = snprintf(
            batch.jsonString + pos, sizeof(batch.jsonString) - (size_t)pos,
            "%s{\"k\":\"%s\",\"c\":\"%s\",\"id\":\"%s\",\"dlc\":%u,\"d\":\"%02X %02X %02X %02X %02X %02X %02X %02X\"}",
            first ? "" : ",",
            PARAM_KEYS[i],
            rawCanIsIso ? ISO_CODES[i] : SAE_CODES[i],
            idStr,
            (unsigned)rawCanDlc[i],
            rawCanData[i][0], rawCanData[i][1], rawCanData[i][2], rawCanData[i][3],
            rawCanData[i][4], rawCanData[i][5], rawCanData[i][6], rawCanData[i][7]);
        if (written <= 0 || pos + written >= (int)sizeof(batch.jsonString) - 4) break;
        pos += written;
        first = false;
      }
      if (!first && pos < (int)sizeof(batch.jsonString) - 3) {
        snprintf(batch.jsonString + pos, sizeof(batch.jsonString) - (size_t)pos, "]}");
        if (xQueueSend(canRawQueue, &batch, 0) != pdTRUE) {
          CanRawBatch droppedRaw;
          xQueueReceive(canRawQueue, &droppedRaw, 0);
          xQueueSend(canRawQueue, &batch, 0);
        }
      }
    }

    // 4. Pemulihan TWAI CAN Non-Destruktif: Gunakan twai_initiate_recovery() saat BUS_OFF saja
    //    (tanpa uninstall/install driver yang memicu glitch pin TX ke Node 1 & Node 2)
    if (now - lastWatchdogCheck >= 250) {
      lastWatchdogCheck = now;
      twai_status_info_t status;
      if (twai_get_status_info(&status) == ESP_OK) {
        if (status.state == TWAI_STATE_BUS_OFF) {
          currentCanBusOk = false;
          if (now - lastRecoveryAttempt >= 1500) {
            lastRecoveryAttempt = now;
            twai_initiate_recovery();
          }
        } else if (status.state == TWAI_STATE_STOPPED) {
          currentCanBusOk = false;
          if (now - lastRecoveryAttempt >= 1500) {
            lastRecoveryAttempt = now;
            twai_start();
          }
        } else if (status.state == TWAI_STATE_RECOVERING) {
          currentCanBusOk = false;
        }
      }
      bool canLive = hasReceivedCan && (now - lastRealCanRxTime <= 1500);
      updateCanDiag(currentCanFps, currentCanBusOk, canLive, lastRealCanRxTime);
    }

    // 5. Hitung laju frame CAN (fps) setiap 1 detik untuk diagnostik OLED
    if (now - lastFpsCalcTime >= 1000) {
      lastFpsCalcTime = now;
      currentCanFps = canRxFrameWindow;
      canRxFrameWindow = 0;
      bool canLive = hasReceivedCan && (now - lastRealCanRxTime <= 1500);
      updateCanDiag(currentCanFps, currentCanBusOk, canLive, lastRealCanRxTime);
    }

    vTaskDelay(pdMS_TO_TICKS(5));
  }
}

// ------------------------------------------------------------------------------
// HELPER RENDERING OLED I2C 128x64 (DUAL-COLOR ALIGNED: Y=0..15 HEADER, Y=16..63 BODY)
// ------------------------------------------------------------------------------
static void drawWifiBars(int x, int y, bool connected, int8_t rssi) {
  if (!connected) {
    oled.drawLine(x + 2, y + 2, x + 10, y + 10, SSD1306_WHITE);
    oled.drawLine(x + 10, y + 2, x + 2, y + 10, SSD1306_WHITE);
    return;
  }
  uint8_t bars = 1;
  if (rssi >= -60) bars = 4;
  else if (rssi >= -70) bars = 3;
  else if (rssi >= -80) bars = 2;

  for (uint8_t i = 0; i < 4; i++) {
    int barH = 3 + i * 2;
    int bx = x + i * 4;
    int by = y + (10 - barH);
    if (i < bars) {
      oled.fillRect(bx, by, 3, barH, SSD1306_WHITE);
    } else {
      oled.drawRect(bx, by, 3, barH, SSD1306_WHITE);
    }
  }
}

static void drawOledHeader(const char *title, bool wifiConn, int8_t rssi,
                           bool heartbeatOn, uint8_t pageIdx, bool invertedTitle,
                           int dividerWidth) {
  if (invertedTitle) {
    oled.fillRect(0, 0, 74, 13, SSD1306_WHITE);
    oled.setTextColor(SSD1306_BLACK);
    oled.setCursor(3, 3);
    oled.print(title);
    oled.setTextColor(SSD1306_WHITE);
  } else {
    oled.setTextColor(SSD1306_WHITE);
    oled.setCursor(0, 3);
    oled.print(title);
  }

  drawWifiBars(78, 1, wifiConn, rssi);

  // Heartbeat dot (berkedip penuh saat MQTT publish sukses)
  if (heartbeatOn) {
    oled.fillCircle(101, 6, 3, SSD1306_WHITE);
  } else {
    oled.drawCircle(101, 6, 3, SSD1306_WHITE);
  }

  // Indikator halaman (2 titik di pojok kanan atas)
  if (pageIdx == 0) {
    oled.fillCircle(114, 6, 2, SSD1306_WHITE);
    oled.drawCircle(122, 6, 2, SSD1306_WHITE);
  } else {
    oled.drawCircle(114, 6, 2, SSD1306_WHITE);
    oled.fillCircle(122, 6, 2, SSD1306_WHITE);
  }

  if (dividerWidth > OLED_WIDTH) dividerWidth = OLED_WIDTH;
  if (dividerWidth > 0) {
    oled.drawFastHLine(0, 15, dividerWidth, SSD1306_WHITE);
  }
}

static void drawAlertToast(uint8_t state) {
  // Kotak pop-up mengambang di atas area body (x=8..119, y=20..55)
  oled.fillRect(8, 20, 112, 36, SSD1306_BLACK);
  oled.drawRect(8, 20, 112, 36, SSD1306_WHITE);
  oled.drawRect(10, 22, 108, 32, SSD1306_WHITE);

  // Header toast inverted
  oled.fillRect(10, 22, 108, 11, SSD1306_WHITE);
  oled.setTextColor(SSD1306_BLACK);
  oled.setCursor(28, 24);
  oled.print("! ALERT TX !");
  oled.setTextColor(SSD1306_WHITE);

  const char *label = (state == 3) ? "CRITICAL ALARM" : "WARNING ALERT";
  int labelW = (int)strlen(label) * 6;
  oled.setCursor((OLED_WIDTH - labelW) / 2, 36);
  oled.print(label);

  oled.setCursor(19, 45);
  oled.print("SENT -> /alerts");
}

static void drawFlowNode(int x, int y, int w, int h, const char *label, bool alert) {
  if (alert) {
    oled.fillRoundRect(x, y, w, h, 2, SSD1306_WHITE);
    oled.setTextColor(SSD1306_BLACK);
  } else {
    oled.drawRoundRect(x, y, w, h, 2, SSD1306_WHITE);
    oled.setTextColor(SSD1306_WHITE);
  }
  int textW = (int)strlen(label) * 6;
  oled.setCursor(x + (w - textW) / 2, y + 2);
  oled.print(label);
  oled.setTextColor(SSD1306_WHITE);
}

static void drawFlowArrows(int x, int y, bool active, uint8_t phase) {
  if (!active) {
    oled.drawLine(x + 4, y + 2, x + 10, y + 8, SSD1306_WHITE);
    oled.drawLine(x + 10, y + 2, x + 4, y + 8, SSD1306_WHITE);
    return;
  }
  for (uint8_t i = 0; i < 3; i++) {
    int ax = x + i * 5;
    int ay = y + 5;
    if (i == phase) {
      oled.fillTriangle(ax, ay - 3, ax, ay + 3, ax + 3, ay, SSD1306_WHITE);
    } else {
      oled.drawLine(ax, ay - 2, ax + 2, ay, SSD1306_WHITE);
      oled.drawLine(ax + 2, ay, ax, ay + 2, SSD1306_WHITE);
    }
  }
}

static void drawMeterBar(int x, int y, int w, int h, uint8_t pct) {
  if (pct > 100) pct = 100;
  oled.drawRect(x, y, w, h, SSD1306_WHITE);
  int fillW = ((w - 2) * pct) / 100;
  if (fillW > 0) {
    oled.fillRect(x + 1, y + 1, fillW, h - 2, SSD1306_WHITE);
  }
}

static void formatUptime(uint32_t ms, char *out, size_t outSize) {
  uint32_t sec = ms / 1000UL;
  uint32_t hrs = (sec / 3600UL) % 100UL;
  uint32_t mins = (sec % 3600UL) / 60UL;
  uint32_t s = sec % 60UL;
  snprintf(out, outSize, "%02lu:%02lu:%02lu",
           (unsigned long)hrs, (unsigned long)mins, (unsigned long)s);
}

// ------------------------------------------------------------------------------
// TASK CORE 1 (PRIORITAS 1): OLED I2C 2-HALAMAN AUTO-CYCLE & ALERT OVERRIDE
// ------------------------------------------------------------------------------
void oledDisplayTask(void *pvParameters) {
  Wire.begin(OLED_SDA_PIN, OLED_SCL_PIN);
  Wire.setClock(400000);

  if (!oled.begin(SSD1306_SWITCHCAPVCC, OLED_I2C_ADDR)) {
    Serial.println("[OLED] SSD1306 tidak terdeteksi di 0x3C (SDA=16, SCL=17). Task OLED berhenti.");
    vTaskDelete(NULL);
    return;
  }

  oled.cp437(true);
  oled.setTextSize(1);
  oled.setTextWrap(false);

  constexpr uint8_t SPARK_SAMPLES = 30;
  uint16_t sparkBuf[SPARK_SAMPLES] = {0};
  uint8_t sparkHead = 0;

  uint8_t currentPage = 0;
  uint8_t animPhase = 0;
  bool isDimmed = false;
  unsigned long lastPageSwitch = millis();
  unsigned long lastSparkSample = millis();
  char lineBuf[32];

  while (true) {
    unsigned long now = millis();

    GatewayStatusSnapshot snap;
    GatewayDiagMetrics diag;
    portENTER_CRITICAL(&gwStatusMux);
    snap = gwStatus;
    diag = gwDiag;
    portEXIT_CRITICAL(&gwStatusMux);

    // Update sliding window sparkline tiap 1 detik
    if (now - lastSparkSample >= 1000) {
      lastSparkSample = now;
      sparkBuf[sparkHead] = diag.canFps;
      sparkHead = (sparkHead + 1) % SPARK_SAMPLES;
    }

    animPhase = (animPhase + 1) % 3;
    bool heartbeatOn = (diag.lastPubMs > 0) && (now - diag.lastPubMs < 350);
    bool hasAlert = diag.bootDone && (!snap.wifiConnected || !snap.mqttConnected || !diag.canBusOk);
    bool popupActive = (diag.alertPopupUntilMs > 0) && ((int32_t)(diag.alertPopupUntilMs - now) > 0);

    // Auto-Dim Anti Burn-In: redup jika CAN idle >= 1 menit (60.000 ms)
    uint32_t idleMs = (diag.lastCanRxMs > 0) ? (now - diag.lastCanRxMs) : now;
    bool shouldDim = diag.bootDone && !diag.otaActive && !diag.apModeActive &&
                     !hasAlert && !popupActive && (idleMs >= 60000UL);
    if (shouldDim != isDimmed) {
      isDimmed = shouldDim;
      oled.dim(isDimmed);
    }

    // Auto-cycle 2 halaman setiap 5 detik (pause otomatis saat ada alert/OTA/AP)
    if (!diag.otaActive && !hasAlert && !diag.apModeActive && diag.bootDone &&
        (now - lastPageSwitch >= 5000)) {
      lastPageSwitch = now;
      currentPage = (currentPage + 1) % 2;
    }

    int cycleLineW = (int)constrain(((now - lastPageSwitch) * (unsigned long)OLED_WIDTH) / 5000UL,
                                    0UL, (unsigned long)OLED_WIDTH);

    oled.clearDisplay();
    oled.setTextColor(SSD1306_WHITE);

    if (diag.otaActive) {
      // MODE LAYAR PROGRESS OTA REAL-TIME (ARDUINOTA & WEBOTA)
      oled.fillRect(0, 0, OLED_WIDTH, 13, SSD1306_WHITE);
      oled.setTextColor(SSD1306_BLACK);
      const char *otaTitle = diag.otaDone
                                 ? (diag.otaError ? "OTA FAILED!" : "OTA COMPLETE")
                                 : "OTA FLASHING";
      int titleW = (int)strlen(otaTitle) * 6;
      oled.setCursor((OLED_WIDTH - titleW) / 2, 3);
      oled.print(otaTitle);
      oled.setTextColor(SSD1306_WHITE);
      oled.drawFastHLine(0, 15, OLED_WIDTH, SSD1306_WHITE);

      if (diag.otaDone) {
        drawMeterBar(4, 24, 120, 12, diag.otaError ? 0 : 100);
        oled.setCursor(diag.otaError ? 16 : 22, 44);
        oled.print(diag.otaError ? "UPDATE ERROR!" : "REBOOTING...");
      } else if (diag.otaKnownTotal) {
        drawMeterBar(4, 24, 120, 12, diag.otaPercent);
        snprintf(lineBuf, sizeof(lineBuf), "Progress: %u%%", (unsigned int)diag.otaPercent);
        oled.setCursor(22, 42);
        oled.print(lineBuf);
        snprintf(lineBuf, sizeof(lineBuf), "%lu KB received",
                 (unsigned long)(diag.otaBytes / 1024UL));
        oled.setCursor(16, 53);
        oled.print(lineBuf);
      } else {
        // WebOTA (total size tidak diketahui sebelumnya): bar animasi + KB
        oled.drawRect(4, 24, 120, 12, SSD1306_WHITE);
        int sweepX = 6 + (int)((now / 40UL) % 88UL);
        oled.fillRect(sweepX, 26, 28, 8, SSD1306_WHITE);
        snprintf(lineBuf, sizeof(lineBuf), "WebOTA: %lu KB",
                 (unsigned long)(diag.otaBytes / 1024UL));
        oled.setCursor(18, 43);
        oled.print(lineBuf);
        oled.setCursor(16, 54);
        oled.print("Jangan matikan!");
      }
    } else if (diag.apModeActive) {
      // MODE HOTSPOT KONFIGURASI WIFIMANAGER
      oled.fillRect(0, 0, OLED_WIDTH, 13, SSD1306_WHITE);
      oled.setTextColor(SSD1306_BLACK);
      oled.setCursor(18, 3);
      oled.print("WIFI SETUP AP");
      oled.setTextColor(SSD1306_WHITE);
      oled.drawFastHLine(0, 15, OLED_WIDTH, SSD1306_WHITE);

      oled.setCursor(0, 20);
      oled.print("AP:CAT950L-Gateway-AP");
      oled.setCursor(0, 32);
      oled.print("PASS: (OPEN / NONE)");
      oled.setCursor(0, 44);
      oled.print("URL : 192.168.4.1");
      oled.setCursor(0, 55);
      oled.print("Buka browser di HP");
    } else if (!diag.bootDone && now < 12000) {
      // BOOT SPLASH SCREEN
      oled.setCursor(16, 3);
      oled.print("GATEWAY INIT...");
      oled.drawFastHLine(0, 15, OLED_WIDTH, SSD1306_WHITE);

      oled.setCursor(4, 20);
      oled.print(diag.canBusOk ? "CAN TWAI : OK" : "CAN TWAI : INIT");
      oled.setCursor(4, 31);
      oled.print(snap.wifiConnected ? "WIFI STA : OK" : "WIFI STA : ...");
      oled.setCursor(4, 42);
      oled.print(snap.mqttConnected ? "MQTT EMQX: OK" : "MQTT EMQX: ...");

      uint8_t pct = 25;
      if (diag.canBusOk) pct += 25;
      if (snap.wifiConnected) pct += 25;
      if (snap.mqttConnected) pct += 25;
      drawMeterBar(4, 54, 120, 8, pct);
    } else if (hasAlert) {
      // ALERT OVERRIDE BANNER
      drawOledHeader("GW ALERT", snap.wifiConnected, snap.rssi, heartbeatOn, currentPage, true, OLED_WIDTH);

      const char *alertMsg = "LINK FAULT";
      if (!snap.wifiConnected) alertMsg = "WIFI DISCONNECTED";
      else if (!snap.mqttConnected) alertMsg = "MQTT RECONNECTING";
      else if (!diag.canBusOk) alertMsg = "CAN BUS-OFF FAULT";

      bool blinkInvert = ((now / 500) % 2) == 0;
      if (blinkInvert) {
        oled.fillRect(0, 18, OLED_WIDTH, 13, SSD1306_WHITE);
        oled.setTextColor(SSD1306_BLACK);
      } else {
        oled.drawRect(0, 18, OLED_WIDTH, 13, SSD1306_WHITE);
        oled.setTextColor(SSD1306_WHITE);
      }
      int msgW = (int)strlen(alertMsg) * 6;
      oled.setCursor((OLED_WIDTH - msgW) / 2, 21);
      oled.print(alertMsg);
      oled.setTextColor(SSD1306_WHITE);

      snprintf(lineBuf, sizeof(lineBuf), "CAN:%ufps %s",
               (unsigned int)diag.canFps, diag.canBusOk ? "OK" : "ERR");
      oled.setCursor(0, 35);
      oled.print(lineBuf);

      snprintf(lineBuf, sizeof(lineBuf), "RSSI:%ddBm ERR:%lu",
               (int)snap.rssi, (unsigned long)diag.errCount);
      oled.setCursor(0, 45);
      oled.print(lineBuf);

      char upStr[12];
      formatUptime(now, upStr, sizeof(upStr));
      snprintf(lineBuf, sizeof(lineBuf), "UP:%s  PUB:%lu",
               upStr, (unsigned long)snap.txCount);
      oled.setCursor(0, 55);
      oled.print(lineBuf);
    } else if (currentPage == 0) {
      // HALAMAN 1: LIVE FLOW & TRAFFIC
      drawOledHeader("LIVE FLOW", snap.wifiConnected, snap.rssi, heartbeatOn, 0, false, cycleLineW);

      // Diagram aliran paket animasi: [CAN] >>> [GW] >>> [EMQX]
      drawFlowNode(2, 18, 28, 11, "CAN", !diag.canBusOk || !diag.canActive);
      drawFlowArrows(33, 18, diag.canBusOk && diag.canActive, animPhase);
      drawFlowNode(50, 18, 22, 11, "GW", false);
      drawFlowArrows(75, 18, snap.mqttConnected, animPhase);
      drawFlowNode(92, 18, 34, 11, "EMQX", !snap.mqttConnected);

      // Baris status ringkas di bawah diagram
      snprintf(lineBuf, sizeof(lineBuf), "%ufps", (unsigned int)diag.canFps);
      oled.setCursor(2, 31);
      oled.print(lineBuf);

      oled.setCursor(44, 31);
      oled.print(diag.canBusOk ? (diag.canActive ? "BUS-OK" : "IDLE") : "BUS-OFF");

      oled.setCursor(100, 31);
      oled.print(snap.mqttConnected ? "QoS1" : "OFF");

      // Mini Sparkline Traffic (y = 40..53, tinggi 14px)
      uint16_t peak = 30;
      for (uint8_t i = 0; i < SPARK_SAMPLES; i++) {
        if (sparkBuf[i] > peak) peak = sparkBuf[i];
      }
      oled.drawFastHLine(4, 53, 120, SSD1306_WHITE);
      for (uint8_t i = 0; i < SPARK_SAMPLES; i++) {
        uint8_t idx = (sparkHead + i) % SPARK_SAMPLES;
        int barH = (int)((uint32_t)sparkBuf[idx] * 12UL / peak);
        if (barH > 12) barH = 12;
        if (barH > 0) {
          oled.fillRect(4 + i * 4, 53 - barH, 3, barH, SSD1306_WHITE);
        }
      }

      // Footer counter PUB & ERR
      snprintf(lineBuf, sizeof(lineBuf), "PUB:%lu", (unsigned long)snap.txCount);
      oled.setCursor(0, 56);
      oled.print(lineBuf);

      snprintf(lineBuf, sizeof(lineBuf), "ERR:%lu", (unsigned long)diag.errCount);
      int errX = OLED_WIDTH - (int)strlen(lineBuf) * 6;
      oled.setCursor(errX, 56);
      oled.print(lineBuf);

      if (popupActive) {
        drawAlertToast(diag.lastAlertState);
      }
    } else {
      // HALAMAN 2: NETWORK & SYSTEM HEALTH
      drawOledHeader("SYS & NET", snap.wifiConnected, snap.rssi, heartbeatOn, 1, false, cycleLineW);

      // IP Lokal penuh
      if (snap.wifiConnected) {
        snprintf(lineBuf, sizeof(lineBuf), "IP  :%u.%u.%u.%u",
                 snap.ip[0], snap.ip[1], snap.ip[2], snap.ip[3]);
      } else {
        snprintf(lineBuf, sizeof(lineBuf), "IP  :DISCONNECTED");
      }
      oled.setCursor(0, 19);
      oled.print(lineBuf);

      // RSSI + Bar Meter (-100..-40 dBm -> 0..100%)
      snprintf(lineBuf, sizeof(lineBuf), "RSSI:%ddBm", (int)snap.rssi);
      oled.setCursor(0, 30);
      oled.print(lineBuf);
      int rssiPct = snap.wifiConnected ? constrain((snap.rssi + 100) * 100 / 60, 0, 100) : 0;
      drawMeterBar(72, 31, 54, 7, (uint8_t)rssiPct);

      // Free Heap + Bar Meter (referensi ~320KB total heap ESP32)
      uint32_t freeKb = ESP.getFreeHeap() / 1024UL;
      snprintf(lineBuf, sizeof(lineBuf), "HEAP:%luKB", (unsigned long)freeKb);
      oled.setCursor(0, 41);
      oled.print(lineBuf);
      uint8_t heapPct = (uint8_t)constrain((int)(freeKb * 100UL / 320UL), 0, 100);
      drawMeterBar(72, 42, 54, 7, heapPct);

      // Uptime + Status Broker
      char upStr[12];
      formatUptime(now, upStr, sizeof(upStr));
      snprintf(lineBuf, sizeof(lineBuf), "UP:%s", upStr);
      oled.setCursor(0, 54);
      oled.print(lineBuf);

      const char *mqStr = snap.mqttConnected ? "EMQX OK" : "RETRY";
      int mqX = OLED_WIDTH - (int)strlen(mqStr) * 6;
      oled.setCursor(mqX, 54);
      oled.print(mqStr);

      if (popupActive) {
        drawAlertToast(diag.lastAlertState);
      }
    }

    oled.display();
    vTaskDelay(pdMS_TO_TICKS(200));
  }
}

// ------------------------------------------------------------------------------
// SETUP UTAMA
// ------------------------------------------------------------------------------
void setup() {
  Serial.begin(115200);

  pinMode(PIN_STATUS_LED, OUTPUT);
  digitalWrite(PIN_STATUS_LED, LOW);

  // Inisialisasi Driver TWAI CAN Bus (SN65HVD230)
  initTWAI();

  delay(200);
  Serial.println("\n=======================================================");
  Serial.println("  ESP32 NODE 3: IOT GATEWAY TO EMQX CLOUD (CAN BUS)");
  Serial.println("  CATERPILLAR 950L SAE J1939 TELEMETRY ECOSYSTEM");
  Serial.println("  HARDWARE: SN65HVD230 CAN BUS TRANSCEIVER (CAN_H & CAN_L)");
  Serial.println("=======================================================");

  // Buat antrean antar-core (Queue kapasitas 10 paket telemetri & 2 batch raw CAN)
  telemetryQueue = xQueueCreate(10, sizeof(IngestedTelemetry));
  canRawQueue = xQueueCreate(2, sizeof(CanRawBatch));

  // 1. Task Jaringan & MQTT pada CORE 0
  xTaskCreatePinnedToCore(mqttNetworkTask, "MQTT_Network_Task", 8192, NULL, 2,
                          NULL, 0);

  // 2. Task Ingestion TWAI CAN pada CORE 1
  xTaskCreatePinnedToCore(canIngestionTask, "CAN_Ingestion_Task", 4096,
                          NULL, 2, NULL, 1);

  // 3. Task Layar Diagnostik OLED I2C pada CORE 1 (Prioritas 1 agar non-blocking)
  xTaskCreatePinnedToCore(oledDisplayTask, "OLED_Display_Task", 4096,
                          NULL, 1, NULL, 1);
}

// ------------------------------------------------------------------------------
// LOOP UTAMA (TIDAK DIPAKAI KARENA TUGAS BERJALAN PADA FREERTOS TASKS)
// ------------------------------------------------------------------------------
void loop() {
  vTaskDelay(pdMS_TO_TICKS(1000));
}
