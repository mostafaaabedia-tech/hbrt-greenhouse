/*
 * ╔══════════════════════════════════════════════════════╗
 * ║      HBRT Smart Greenhouse — ESP32 Firmware         ║
 * ║      Herat Boys Robotic Team                        ║
 * ║      WebSocket CLIENT → Cloud Relay Server          ║
 * ╚══════════════════════════════════════════════════════╝
 *
 * Libraries required (install via Arduino Library Manager):
 *   - ArduinoWebsockets  by Gil Maimon
 *   - ArduinoJson        by Benoit Blanchon
 *   - DHT sensor library by Adafruit
 *   - ESP32Servo         by Kevin Harrington
 *   - U8g2               by olikraus
 */

#include <WiFi.h>
#include <ArduinoWebsockets.h>
#include <ArduinoJson.h>
#include <DHT.h>
#include <ESP32Servo.h>
#include <Wire.h>
#include <U8g2lib.h>

using namespace websockets;

/* ════════════════ CONFIGURATION ════════════════ */

const char* WIFI_SSID     = "YOUR_WIFI_NAME";
const char* WIFI_PASS     = "YOUR_WIFI_PASSWORD";

// Your Railway URL — change this after deploying
// Example: "hbrt-greenhouse-production.up.railway.app"
const char* SERVER_HOST   = "YOUR_APP.up.railway.app";
const int   SERVER_PORT   = 443;
const char* SERVER_PATH   = "/";

/* ════════════════ PIN DEFINITIONS ════════════════ */

#define DHTPIN       4
#define DHTTYPE      DHT11

#define SOIL_PIN     34    // Analog — capacitive soil sensor
#define WATER_PIN    35    // Analog — water level sensor

#define FAN_RELAY    18    // LOW = ON  (active-low relay)
#define PUMP_RELAY   19    // LOW = ON  (active-low relay)
#define SERVO_PIN    13

/* ════════════════ AUTOMATION THRESHOLDS ════════════════ */

#define TEMP_HIGH      35.0   // °C — fan + vent on
#define TEMP_NORMAL    30.0   // °C — fan + vent off
#define HUM_HIGH       65.0   // %  — fan + vent on
#define HUM_NORMAL     55.0   // %  — fan + vent off
#define SOIL_DRY       30     // %  — pump on
#define SOIL_WET       50     // %  — pump off
#define WATER_LOW      15     // %  — alert sent

/* ════════════════ SENSOR & ACTUATOR OBJECTS ════════════════ */

DHT dht(DHTPIN, DHTTYPE);
Servo ventServo;
WebsocketsClient wsClient;
U8G2_SH1106_128X64_NONAME_F_HW_I2C u8g2(U8G2_R0);

/* ════════════════ STATE VARIABLES ════════════════ */

float temperature = 0.0;
float humidity    = 0.0;
int   soil        = 0;
int   water       = 0;

bool fanState   = false;
bool pumpState  = false;
bool servoState = false;
bool autoMode   = true;

bool wsConnected = false;

unsigned long lastSensorRead  = 0;
unsigned long lastSend        = 0;
unsigned long lastReconnect   = 0;
unsigned long lastOLEDUpdate  = 0;

const unsigned long SENSOR_INTERVAL  = 2000;
const unsigned long SEND_INTERVAL    = 2000;
const unsigned long RECONNECT_DELAY  = 5000;
const unsigned long OLED_INTERVAL    = 1000;

/* ════════════════ WEBSOCKET EVENT HANDLER ════════════════ */

void onMessageCallback(WebsocketsMessage msg) {

  StaticJsonDocument<256> doc;
  DeserializationError err = deserializeJson(doc, msg.data());
  if (err) { Serial.println("JSON parse error"); return; }

  // Ignore sensor broadcasts the server echoes back
  if (doc.containsKey("temperature")) return;

  const char* device = doc["device"];
  bool value = doc["value"];

  if (strcmp(device, "fan") == 0) {
    fanState = value;
    autoMode = false;
    Serial.printf("Manual: Fan → %s\n", value ? "ON" : "OFF");
  }
  if (strcmp(device, "pump") == 0) {
    pumpState = value;
    autoMode  = false;
    Serial.printf("Manual: Pump → %s\n", value ? "ON" : "OFF");
  }
  if (strcmp(device, "servo") == 0) {
    servoState = value;
    autoMode   = false;
    Serial.printf("Manual: Servo → %s\n", value ? "OPEN" : "CLOSED");
  }
  if (strcmp(device, "auto") == 0) {
    autoMode = value;
    Serial.printf("Auto mode → %s\n", value ? "ON" : "OFF");
  }

  applyOutputs();
}

void onEventsCallback(WebsocketsEvent event, String data) {
  if (event == WebsocketsEvent::ConnectionOpened) {
    wsConnected = true;
    Serial.println("✔ Connected to cloud server");
    sendData(); // announce immediately
  }
  else if (event == WebsocketsEvent::ConnectionClosed) {
    wsConnected = false;
    Serial.println("✘ Disconnected from server");
  }
  else if (event == WebsocketsEvent::GotPing) {
    wsClient.pong();
  }
}

/* ════════════════ SEND DATA ════════════════ */

void sendData() {
  if (!wsConnected) return;

  StaticJsonDocument<300> doc;
  doc["device"]      = "esp32";
  doc["temperature"] = temperature;
  doc["humidity"]    = humidity;
  doc["soil"]        = soil;
  doc["water"]       = water;
  doc["fan"]         = fanState;
  doc["pump"]        = pumpState;
  doc["servo"]       = servoState;
  doc["auto"]        = autoMode;

  String json;
  serializeJson(doc, json);
  wsClient.send(json);
  Serial.println("TX: " + json);
}

/* ════════════════ READ SENSORS ════════════════ */

void readSensors() {
  float t = dht.readTemperature();
  float h = dht.readHumidity();

  if (!isnan(t)) temperature = t;
  if (!isnan(h)) humidity    = h;

  // Map raw ADC to 0–100%
  int rawSoil  = analogRead(SOIL_PIN);
  int rawWater = analogRead(WATER_PIN);

  soil  = constrain(map(rawSoil,  4095, 0,    0, 100), 0, 100);
  water = constrain(map(rawWater, 0,    4095,  0, 100), 0, 100);
}

/* ════════════════ AUTOMATION LOGIC ════════════════ */

void autoControl() {
  if (!autoMode) return;

  /* ── FAN + VENT SERVO ── */
  // Hysteresis: turn ON when hot/humid, turn OFF when back to normal
  if (temperature >= TEMP_HIGH || humidity >= HUM_HIGH) {
    fanState   = true;
    servoState = true;
  } else if (temperature <= TEMP_NORMAL && humidity <= HUM_NORMAL) {
    fanState   = false;
    servoState = false;
  }
  // Between thresholds → hold current state (hysteresis)

  /* ── WATER PUMP ── */
  // Hysteresis: pump ON when dry, OFF when adequately wet
  if (soil <= SOIL_DRY) {
    pumpState = true;
  } else if (soil >= SOIL_WET) {
    pumpState = false;
  }
  // Between thresholds → hold current pump state
}

/* ════════════════ APPLY OUTPUTS ════════════════ */

void applyOutputs() {
  digitalWrite(FAN_RELAY,  fanState  ? LOW : HIGH);
  digitalWrite(PUMP_RELAY, pumpState ? LOW : HIGH);
  ventServo.write(servoState ? 90 : 0);
}

/* ════════════════ OLED DISPLAY ════════════════ */

void updateOLED() {
  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_6x12_tr);

  // Header
  u8g2.drawStr(0, 10, "HBRT GREENHOUSE");
  u8g2.drawLine(0, 13, 128, 13);

  // Sensor values
  char buf[24];

  u8g2.setCursor(0, 26);
  snprintf(buf, sizeof(buf), "Temp : %.1f C", temperature);
  u8g2.print(buf);

  u8g2.setCursor(0, 38);
  snprintf(buf, sizeof(buf), "Hum  : %.1f %%", humidity);
  u8g2.print(buf);

  u8g2.setCursor(0, 50);
  snprintf(buf, sizeof(buf), "Soil : %d %%", soil);
  u8g2.print(buf);

  u8g2.setCursor(0, 62);
  snprintf(buf, sizeof(buf), "Water: %d %%", water);
  u8g2.print(buf);

  // Status indicator (right side)
  u8g2.setCursor(90, 26);
  u8g2.print(wsConnected ? "NET:OK" : "NO NET");

  u8g2.setCursor(90, 38);
  u8g2.print(autoMode ? "AUTO" : "MAN ");

  u8g2.setCursor(90, 50);
  u8g2.print(fanState  ? "FAN:ON" : "FAN:--");

  u8g2.setCursor(90, 62);
  u8g2.print(pumpState ? "PMP:ON" : "PMP:--");

  u8g2.sendBuffer();
}

/* ════════════════ WIFI CONNECT ════════════════ */

void connectWiFi() {
  Serial.printf("Connecting to WiFi: %s\n", WIFI_SSID);
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);

  int attempts = 0;
  while (WiFi.status() != WL_CONNECTED && attempts < 30) {
    delay(500);
    Serial.print(".");
    attempts++;
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("\nWiFi connected — IP: %s\n", WiFi.localIP().toString().c_str());
  } else {
    Serial.println("\nWiFi failed — restarting");
    ESP.restart();
  }
}

/* ════════════════ WS CONNECT ════════════════ */

void connectWebSocket() {
  Serial.printf("Connecting to wss://%s%s\n", SERVER_HOST, SERVER_PATH);
  wsClient.onMessage(onMessageCallback);
  wsClient.onEvent(onEventsCallback);

  // Connect with SSL (wss://)
  bool ok = wsClient.connect(SERVER_HOST, SERVER_PORT, SERVER_PATH);
  if (!ok) {
    Serial.println("WS connect failed — will retry");
  }
}

/* ════════════════ SETUP ════════════════ */

void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println("\n\n=== HBRT Smart Greenhouse ===");

  // Sensors
  dht.begin();

  // Relays — HIGH = off (active-low)
  pinMode(FAN_RELAY,  OUTPUT); digitalWrite(FAN_RELAY,  HIGH);
  pinMode(PUMP_RELAY, OUTPUT); digitalWrite(PUMP_RELAY, HIGH);

  // Servo
  ventServo.attach(SERVO_PIN);
  ventServo.write(0);

  // OLED
  Wire.begin(21, 22);
  u8g2.begin();
  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_6x12_tr);
  u8g2.drawStr(10, 32, "Starting...");
  u8g2.sendBuffer();

  // WiFi
  connectWiFi();

  // WebSocket
  connectWebSocket();

  Serial.println("Setup complete.");
}

/* ════════════════ LOOP ════════════════ */

void loop() {

  // Keep WebSocket alive — handles ping/pong & messages
  if (wsConnected) {
    wsClient.poll();
  }

  // Auto-reconnect if dropped
  if (!wsConnected && millis() - lastReconnect > RECONNECT_DELAY) {
    lastReconnect = millis();
    Serial.println("Attempting WS reconnect...");
    connectWebSocket();
  }

  // Read sensors every 2s
  if (millis() - lastSensorRead > SENSOR_INTERVAL) {
    lastSensorRead = millis();
    readSensors();
    autoControl();
    applyOutputs();
  }

  // Send data to server every 2s
  if (millis() - lastSend > SEND_INTERVAL) {
    lastSend = millis();
    sendData();
  }

  // Update OLED every 1s
  if (millis() - lastOLEDUpdate > OLED_INTERVAL) {
    lastOLEDUpdate = millis();
    updateOLED();
  }
}
