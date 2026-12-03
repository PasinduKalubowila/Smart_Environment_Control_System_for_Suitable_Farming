#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <DHT.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>   // ArduinoJson v6.x
#include <Wire.h>
#include <LiquidCrystal_I2C.h>

// ==========================================
//   WIFI CREDENTIALS
// ==========================================
const char* ssid     = "Kalubowila Fiber";
const char* password = "Kalubowila@1234";

// ==========================================
//   FIREBASE CONFIG
// ==========================================
#define FIREBASE_URL     "https://data-monitoring-509a1-default-rtdb.asia-southeast1.firebasedatabase.app"
#define FIREBASE_API_KEY "AIzaSyAbvw_jK1h0_wnHOs5YC5vjUFE-vNqnUvE"

// 0 = database rules are open (.read/.write true)  -> simplest, use for testing
// 1 = anonymous auth (rules: auth != null)        -> enable Anonymous sign-in in the console first
#define USE_AUTH 0

// ==========================================
//   PIN SETUP
// ==========================================
#define DHT_PIN           4
#define LIGHT_SENSOR_PIN 34    // 3-pin LDR  ->  DO pin
#define SOIL_MOISTURE_PIN 35
#define FAN_PIN           27
#define PUMP_PIN          26
#define HUMIDIFIER_PIN    14
#define LIGHT_RELAY_PIN   33
#define LED_PIN            2
#define DHT_TYPE DHT22

#define LCD_SDA_PIN      18
#define LCD_SCL_PIN      19
#define LCD_I2C_ADDR     0x27   // Try 0x3F if display shows nothing
#define LCD_COLS         16
#define LCD_ROWS          2

// ==========================================
//   THRESHOLDS & CALIBRATION
// ==========================================
#define TEMP_FAN_ON        30.0
#define TEMP_FAN_OFF       28.0
#define HUMIDITY_ON        60
#define HUMIDITY_OFF       85
#define SOIL_MOISTURE_DRY  3000
#define SOIL_MOISTURE_WET  1500
#define SOIL_MOISTURE_MIN  1000
#define SOIL_MOISTURE_MAX  4095

#define SOIL_SAMPLE_SIZE   3
#define SENSOR_DELAY       100
#define DHT_TIMEOUT_MS     10000

// ==========================================
//   INTERVALS
// ==========================================
#define FIREBASE_SENSOR_INTERVAL   30000
#define FIREBASE_COMMAND_INTERVAL   3000
#define DEVICE_PUSH_MIN_GAP         3000
#define LCD_SCREEN_INTERVAL         3000
const unsigned long SENSOR_READ_INTERVAL = 2000;

// ==========================================
//   OBJECTS
// ==========================================
DHT dht(DHT_PIN, DHT_TYPE);
WebServer server(80);
WiFiClientSecure secureClient;
LiquidCrystal_I2C lcd(LCD_I2C_ADDR, LCD_COLS, LCD_ROWS);

// ==========================================
//   GLOBALS
// ==========================================
float temperature = 0;
float humidity    = 0;
int   soilMoisture = 0;
int   soilPercent  = 0;

float lastValidTemp     = 0;
float lastValidHumidity = 0;
unsigned long lastDHTSuccess = 0;

int  lightRaw = 1;
bool isBright = false;

bool fanMode_Auto        = true;
bool pumpMode_Auto       = true;
bool humidifierMode_Auto = true;
bool lightMode_Auto      = false;

bool fanState        = false;
bool pumpState       = false;
bool humidifierState = false;
bool lightState      = false;

bool devicesDirty = false;          // set whenever a device state/mode changes

unsigned long lastSensorRead   = 0;
unsigned long lastFirebasePush = 0;
unsigned long lastCommandCheck = 0;
unsigned long lastDevicePush   = 0;
unsigned long lastLCDUpdate    = 0;
int lcdScreen = 0;

// Auth token (only used when USE_AUTH == 1)
String idToken = "";
unsigned long tokenFetchedAt = 0;

// ==========================================
//   DEVICE TABLE  (keeps code short)
// ==========================================
struct Device {
  const char* key;     // name used in Firebase + web routes
  const char* label;   // name shown on local web page
  int   pin;
  bool* state;
  bool* autoMode;
};

Device devs[4] = {
  {"fan",        "FAN",        FAN_PIN,         &fanState,        &fanMode_Auto},
  {"pump",       "PUMP",       PUMP_PIN,        &pumpState,       &pumpMode_Auto},
  {"humidifier", "HUMIDIFIER", HUMIDIFIER_PIN,  &humidifierState, &humidifierMode_Auto},
  {"light",      "LIGHT",      LIGHT_RELAY_PIN, &lightState,      &lightMode_Auto}
};

void setDevice(Device &d, bool on) {
  *d.state = on;
  digitalWrite(d.pin, on ? HIGH : LOW);
  devicesDirty = true;
}

// ==========================================
//   FORWARD DECLARATIONS
// ==========================================
void readSensors();
void autoControl();
String getHTML();
void handleRoot();
void handleNotFound();
float readDHTTemperature();
float readDHTHumidity();
int   readSoilMoisture();
void  readLightSensor();
bool  firebasePut(String path, String jsonData);
String firebaseGet(String path);
void pushSensorData();
void pushDeviceStates();
void checkFirebaseCommands();
void updateLCD();

// ==========================================
//   FIREBASE AUTH (anonymous)
// ==========================================
#if USE_AUTH
bool firebaseSignIn() {
  if (WiFi.status() != WL_CONNECTED) return false;
  HTTPClient http;
  secureClient.setInsecure();
  http.begin(secureClient, String("https://identitytoolkit.googleapis.com/v1/accounts:signUp?key=") + FIREBASE_API_KEY);
  http.addHeader("Content-Type", "application/json");
  http.setTimeout(5000);
  int code = http.POST("{\"returnSecureToken\":true}");
  bool ok = false;
  if (code == 200) {
    DynamicJsonDocument d(2048);
    if (!deserializeJson(d, http.getString())) {
      idToken = d["idToken"].as<String>();
      tokenFetchedAt = millis();
      ok = true;
      Serial.println("Firebase: anonymous sign-in OK");
    }
  } else {
    Serial.print("Firebase sign-in failed. HTTP: "); Serial.println(code);
  }
  http.end();
  return ok;
}
#endif

String authQuery() {
#if USE_AUTH
  if (idToken == "" || millis() - tokenFetchedAt > 50UL * 60UL * 1000UL) {
    if (!firebaseSignIn()) return "";
  }
  return "?auth=" + idToken;
#else
  return "";
#endif
}

// ==========================================
//   FIREBASE  PUT / GET
// ==========================================
bool firebasePut(String path, String jsonData) {
  if (WiFi.status() != WL_CONNECTED) return false;
  HTTPClient http;
  String url = String(FIREBASE_URL) + path + ".json" + authQuery();
  secureClient.setInsecure();
  http.begin(secureClient, url);
  http.addHeader("Content-Type", "application/json");
  http.setTimeout(5000);
  int httpCode = http.PUT(jsonData);
  bool success = (httpCode == 200 || httpCode == 204);
  if (!success) {
    Serial.print("Firebase PUT "); Serial.print(path);
    Serial.print(" failed. HTTP: "); Serial.println(httpCode);
  }
  http.end();
  return success;
}

String firebaseGet(String path) {
  if (WiFi.status() != WL_CONNECTED) return "null";
  HTTPClient http;
  String url = String(FIREBASE_URL) + path + ".json" + authQuery();
  secureClient.setInsecure();
  http.begin(secureClient, url);
  http.setTimeout(5000);
  int httpCode = http.GET();
  String payload = "null";
  if (httpCode == 200) {
    payload = http.getString();
  } else {
    Serial.print("Firebase GET "); Serial.print(path);
    Serial.print(" failed. HTTP: "); Serial.println(httpCode);
  }
  http.end();
  return payload;
}

// ==========================================
//   FIREBASE  PUSH SENSOR DATA  (numbers, not strings)
// ==========================================
void pushSensorData() {
  StaticJsonDocument<384> doc;
  doc["temperature"]           = round(temperature * 100.0) / 100.0;
  doc["humidity"]              = round(humidity * 10.0) / 10.0;
  doc["soil_moisture_percent"] = soilPercent;
  doc["light_status"]          = isBright ? "Bright" : "Dark";
  doc["dht_ok"]                = (millis() - lastDHTSuccess < DHT_TIMEOUT_MS);
  doc["updated_at"][".sv"]     = "timestamp";   // Firebase server time (ms)
  String json;
  serializeJson(doc, json);
  bool ok = firebasePut("/sensors", json);
  Serial.println(ok ? "Firebase: Sensor data pushed OK" : "Firebase: Sensor push FAILED");
}

// ==========================================
//   FIREBASE  PUSH DEVICE STATES
// ==========================================
void pushDeviceStates() {
  StaticJsonDocument<512> doc;
  for (int i = 0; i < 4; i++) {
    doc[devs[i].key]["state"] = *devs[i].state;
    doc[devs[i].key]["mode"]  = *devs[i].autoMode ? "auto" : "manual";
  }
  String json;
  serializeJson(doc, json);
  bool ok = firebasePut("/devices", json);
  if (ok) devicesDirty = false;
  lastDevicePush = millis();
  Serial.println(ok ? "Firebase: Device states pushed OK" : "Firebase: Device push FAILED");
}

// ==========================================
//   FIREBASE  CHECK COMMANDS  (clears each command after applying)
//   Page writes:  /commands/fan = true|false      -> manual ON/OFF
//                 /commands/fan_mode = "auto"|"manual"
// ==========================================
void checkFirebaseCommands() {
  String payload = firebaseGet("/commands");
  if (payload == "null" || payload == "") return;

  StaticJsonDocument<512> doc;
  DeserializationError err = deserializeJson(doc, payload);
  if (err) {
    Serial.print("Firebase command parse error: "); Serial.println(err.c_str());
    return;
  }

  for (int i = 0; i < 4; i++) {
    Device &d = devs[i];

    // ON/OFF command  -> always switches device to manual
    if (!doc[d.key].isNull()) {
      bool cmd = doc[d.key].as<bool>();
      *d.autoMode = false;
      setDevice(d, cmd);
      Serial.print("Firebase CMD: "); Serial.print(d.key);
      Serial.println(cmd ? " -> ON" : " -> OFF");
      firebasePut(String("/commands/") + d.key, "null");   // delete processed command
    }

    // Mode command
    String modeKey = String(d.key) + "_mode";
    if (!doc[modeKey].isNull()) {
      String m = doc[modeKey].as<String>();
      *d.autoMode = (m == "auto");
      devicesDirty = true;
      Serial.print("Firebase CMD: "); Serial.print(d.key);
      Serial.print(" mode -> "); Serial.println(m);
      firebasePut("/commands/" + modeKey, "null");
    }
  }
}

// ==========================================
//   DHT22
// ==========================================
float readDHTTemperature() {
  float t = dht.readTemperature();
  if (!isnan(t) && t > -40.0 && t < 80.0) {
    lastValidTemp  = t;
    lastDHTSuccess = millis();
    return t;
  }
  Serial.println("DHT22: bad temperature read, using last good value");
  return lastValidTemp;
}

float readDHTHumidity() {
  float h = dht.readHumidity();
  if (!isnan(h) && h >= 0.0 && h <= 100.0) {
    lastValidHumidity = h;
    return h;
  }
  Serial.println("DHT22: bad humidity read, using last good value");
  return lastValidHumidity;
}

int readSoilMoisture() {
  int sum = 0;
  for (int i = 0; i < SOIL_SAMPLE_SIZE; i++) {
    sum += analogRead(SOIL_MOISTURE_PIN);
    delay(SENSOR_DELAY);
  }
  return sum / SOIL_SAMPLE_SIZE;
}

void readLightSensor() {
  lightRaw = digitalRead(LIGHT_SENSOR_PIN);
  isBright = (lightRaw == LOW);
}

void readSensors() {
  if (millis() - lastSensorRead >= SENSOR_READ_INTERVAL) {
    lastSensorRead = millis();

    temperature  = readDHTTemperature();
    humidity     = readDHTHumidity();
    soilMoisture = readSoilMoisture();
    soilPercent  = constrain(map(soilMoisture, SOIL_MOISTURE_MAX, SOIL_MOISTURE_MIN, 0, 100), 0, 100);
    readLightSensor();

    if (millis() - lastDHTSuccess > DHT_TIMEOUT_MS) {
      Serial.println("WARNING: DHT22 not responding - check wiring!");
    }

    Serial.println("\n=== SENSOR DATA ===");
    Serial.print("Temp: ");     Serial.print(temperature, 2); Serial.println(" C");
    Serial.print("Humidity: "); Serial.print(humidity, 1);    Serial.println(" %");
    Serial.print("Soil: ");     Serial.print(soilPercent);    Serial.println(" %");
    Serial.print("Light: ");    Serial.println(isBright ? "Bright" : "Dark");
  }
}

// ==========================================
//   AUTO CONTROL
// ==========================================
void autoControl() {
  if (fanMode_Auto) {
    if (temperature >= TEMP_FAN_ON && !fanState) {
      setDevice(devs[0], true);
      Serial.println("FAN ON  - Temp high");
    } else if (temperature <= TEMP_FAN_OFF && fanState) {
      setDevice(devs[0], false);
      Serial.println("FAN OFF - Temp normal");
    }
  }

  if (humidifierMode_Auto) {
    if (humidity <= HUMIDITY_ON && !humidifierState) {
      setDevice(devs[2], true);
      Serial.println("HUMIDIFIER ON  - Humidity low");
      if (!fanState) { setDevice(devs[0], true); Serial.println("FAN ON - With humidifier"); }
    } else if (humidity >= HUMIDITY_OFF && humidifierState) {
      setDevice(devs[2], false);
      Serial.println("HUMIDIFIER OFF - Humidity good");
    }
  }

  if (pumpMode_Auto) {
    if (soilMoisture > SOIL_MOISTURE_DRY && !pumpState) {
      setDevice(devs[1], true);
      Serial.println("PUMP ON  - Soil dry");
    } else if (soilMoisture <= SOIL_MOISTURE_WET && pumpState) {
      setDevice(devs[1], false);
      Serial.println("PUMP OFF - Soil wet");
    }
  }

  // Grow light: in AUTO mode it turns on when it is dark
  if (lightMode_Auto) {
    if (!isBright && !lightState) {
      setDevice(devs[3], true);
      Serial.println("LIGHT ON  - Dark");
    } else if (isBright && lightState) {
      setDevice(devs[3], false);
      Serial.println("LIGHT OFF - Bright");
    }
  }
}

// ==========================================
//   LCD  - 4 rotating screens
// ==========================================
void updateLCD() {
  lcd.clear();
  bool dhtOk = (millis() - lastDHTSuccess < DHT_TIMEOUT_MS);

  switch (lcdScreen) {
    case 0:
      lcd.setCursor(0, 0);
      lcd.print("Temp: ");
      if (dhtOk) { lcd.print(String(temperature, 1)); lcd.print((char)223); lcd.print("C"); }
      else lcd.print("ERR");
      lcd.setCursor(0, 1);
      lcd.print("Humidity: ");
      if (dhtOk) { lcd.print(String((int)humidity)); lcd.print("%"); }
      else lcd.print("ERR");
      break;

    case 1:
      lcd.setCursor(0, 0);
      lcd.print("Soil Moisture:");
      lcd.setCursor(0, 1);
      lcd.print(String(soilPercent));
      lcd.print("% ");
      if (soilPercent < 30)      lcd.print("[DRY]");
      else if (soilPercent > 70) lcd.print("[WET]");
      else                       lcd.print("[OK] ");
      break;

    case 2:
      lcd.setCursor(0, 0);
      lcd.print("Light: ");
      lcd.print(isBright ? "BRIGHT" : "DARK  ");
      lcd.setCursor(0, 1);
      lcd.print(WiFi.status() == WL_CONNECTED ? "WiFi: Connected " : "WiFi: No Conn.  ");
      break;

    case 3:
      lcd.setCursor(0, 0);
      lcd.print("F:"); lcd.print(fanState ? "ON " : "OFF");
      lcd.print(" P:"); lcd.print(pumpState ? "ON " : "OFF");
      lcd.setCursor(0, 1);
      lcd.print("H:"); lcd.print(humidifierState ? "ON " : "OFF");
      lcd.print(" L:"); lcd.print(lightState ? "ON " : "OFF");
      break;
  }
  lcdScreen = (lcdScreen + 1) % 4;
}

// ==========================================
//   LOCAL HTML PAGE
// ==========================================
String getHTML() {
  bool   dhtOk      = (millis() - lastDHTSuccess < DHT_TIMEOUT_MS);
  String lightLabel = isBright ? "Bright" : "Dark";
  String lightIcon  = isBright ? "&#9728;" : "&#9790;";
  String lightBg    = isBright ? "#FFF9C4" : "#263238";
  String lightTxt   = isBright ? "#F57F17" : "#B0BEC5";

  String html = "<!DOCTYPE html><html><head>";
  html += "<meta charset='UTF-8'>";
  html += "<title>Smart Ginger Plant Monitor</title>";
  html += "<meta name='viewport' content='width=device-width, initial-scale=1.0'>";
  html += "<style>";
  html += "* { margin:0; padding:0; box-sizing:border-box; }";
  html += "body { font-family:Arial,sans-serif; background:linear-gradient(135deg,#667eea 0%,#764ba2 100%); min-height:100vh; padding:20px; }";
  html += ".container { max-width:1400px; margin:0 auto; }";
  html += ".header { text-align:center; color:white; margin-bottom:30px; }";
  html += ".header h1 { font-size:2.5em; margin-bottom:10px; }";
  html += ".header p  { font-size:1.1em; opacity:0.9; }";
  html += ".grid { display:grid; grid-template-columns:repeat(auto-fit,minmax(250px,1fr)); gap:20px; margin-bottom:30px; }";
  html += ".card { background:white; border-radius:15px; padding:20px; box-shadow:0 8px 32px rgba(0,0,0,0.1); text-align:center; }";
  html += ".card h3 { color:#667eea; font-size:0.9em; margin-bottom:10px; }";
  html += ".card .value { font-size:2.2em; font-weight:bold; color:#667eea; }";
  html += ".card .value.warn { color:#cc0000; }";
  html += ".light-card { border-radius:15px; padding:20px; box-shadow:0 8px 32px rgba(0,0,0,0.15); text-align:center; }";
  html += ".light-card h3 { font-size:0.9em; margin-bottom:10px; }";
  html += ".light-card .light-icon  { font-size:2em; margin-bottom:6px; }";
  html += ".light-card .light-value { font-size:2em; font-weight:bold; }";
  html += ".device-section { display:grid; grid-template-columns:repeat(auto-fit,minmax(280px,1fr)); gap:20px; margin-bottom:30px; }";
  html += ".device-card { background:white; border-radius:15px; padding:20px; box-shadow:0 8px 32px rgba(0,0,0,0.1); }";
  html += ".device-header { display:flex; justify-content:space-between; align-items:center; margin-bottom:15px; padding-bottom:10px; border-bottom:2px solid #f0f0f0; }";
  html += ".device-name { font-size:1.3em; font-weight:bold; color:#333; }";
  html += ".status-badge { padding:5px 15px; border-radius:20px; font-weight:bold; font-size:0.9em; }";
  html += ".status-on  { background:#90EE90; color:#155724; }";
  html += ".status-off { background:#FFB6C6; color:#721c24; }";
  html += ".buttons { display:flex; gap:10px; margin-bottom:15px; }";
  html += ".btn { flex:1; padding:12px 20px; border:none; border-radius:8px; cursor:pointer; font-weight:bold; font-size:1em; transition:all 0.2s; text-align:center; display:block; }";
  html += ".btn-on  { background:#667eea; color:white; }";
  html += ".btn-on:hover { background:#5568d3; transform:scale(1.02); }";
  html += ".btn-off { background:#e8e8e8; color:#333; border:2px solid #ddd; }";
  html += ".switch-container { margin-top:15px; }";
  html += ".switch { position:relative; display:inline-block; width:80px; height:34px; }";
  html += ".switch input { opacity:0; width:0; height:0; }";
  html += ".slider { position:absolute; cursor:pointer; top:0; left:0; right:0; bottom:0; background-color:#ccc; transition:0.4s; border-radius:34px; }";
  html += ".slider:before { position:absolute; content:''; height:26px; width:26px; left:4px; bottom:4px; background-color:white; transition:0.4s; border-radius:50%; }";
  html += "input:checked + .slider { background-color:#17a2b8; }";
  html += "input:checked + .slider:before { transform:translateX(46px); }";
  html += ".mode-text { display:inline-block; margin-left:10px; font-weight:bold; color:#333; }";
  html += ".badge { padding:8px 15px; border-radius:8px; font-size:0.85em; text-align:center; margin-bottom:20px; }";
  html += ".badge-info  { background:#FFF3CD; border:1px solid #ffc107; color:#856404; }";
  html += ".badge-error { background:#FFCCCC; border:1px solid #cc0000; color:#cc0000; }";
  html += ".ip-section { background:white; padding:20px; border-radius:15px; text-align:center; box-shadow:0 8px 32px rgba(0,0,0,0.1); color:#333; }";
  html += ".ip-address { font-size:1.3em; font-weight:bold; color:#667eea; font-family:monospace; margin-top:10px; }";
  html += "@media(max-width:768px){ .header h1{font-size:1.8em;} .grid,.device-section{grid-template-columns:1fr;} }";
  html += "</style>";
  html += "<script>";
  html += "function controlDevice(d,a){var x=new XMLHttpRequest();x.open('POST','/'+d+'/'+a,true);x.onload=function(){location.reload();};x.send();}";
  html += "function toggleMode(d){var x=new XMLHttpRequest();x.open('POST','/'+d+'/mode',true);x.onload=function(){location.reload();};x.send();}";
  html += "setInterval(function(){location.reload();},10000);";
  html += "</script>";
  html += "</head><body><div class='container'>";

  html += "<div class='header'><h1>Smart Ginger Plant Monitor</h1><p>Real-time monitoring and control system</p></div>";
  html += "<div class='badge badge-info'>Firebase Realtime Database: data-monitoring-509a1 | Syncing every 30s</div>";

  if (!dhtOk) {
    html += "<div class='badge badge-error'>&#9888; DHT22 sensor not responding - check wiring on GPIO 4!</div>";
  }

  html += "<div class='grid'>";

  html += "<div class='card'><h3>Temperature</h3>";
  html += "<div class='value" + String(!dhtOk ? " warn" : "") + "'>";
  html += String(temperature, 2) + "&#176;C";
  if (!dhtOk) html += "<div style='font-size:0.4em;margin-top:4px;'>last known value</div>";
  html += "</div></div>";

  html += "<div class='card'><h3>Humidity</h3>";
  html += "<div class='value" + String(!dhtOk ? " warn" : "") + "'>";
  html += String((int)humidity) + "%";
  if (!dhtOk) html += "<div style='font-size:0.4em;margin-top:4px;'>last known value</div>";
  html += "</div></div>";

  html += "<div class='card'><h3>Soil Moisture</h3><div class='value'>" + String(soilPercent) + "%</div></div>";

  html += "<div class='light-card' style='background:" + lightBg + ";'>";
  html += "<h3 style='color:" + lightTxt + ";'>Light Level</h3>";
  html += "<div class='light-icon'  style='color:" + lightTxt + ";'>" + lightIcon + "</div>";
  html += "<div class='light-value' style='color:" + lightTxt + ";'>" + lightLabel + "</div>";
  html += "</div>";

  html += "</div>";

  html += "<div class='device-section'>";
  for (int i = 0; i < 4; i++) {
    Device &d = devs[i];
    String key = d.key;
    bool on = *d.state;
    bool au = *d.autoMode;
    html += "<div class='device-card'>";
    html += "<div class='device-header'><div class='device-name'>" + String(d.label) + "</div>";
    html += "<div class='status-badge status-" + String(on ? "on" : "off") + "'>" + String(on ? "ON" : "OFF") + "</div></div>";
    html += "<div class='buttons'>";
    html += "<button class='btn btn-on'  onclick='controlDevice(\"" + key + "\",\"on\")'>ON</button>";
    html += "<button class='btn btn-off' onclick='controlDevice(\"" + key + "\",\"off\")'>OFF</button>";
    html += "</div><div class='switch-container'>";
    html += "<label class='switch'><input type='checkbox' " + String(au ? "checked" : "") + " onclick='toggleMode(\"" + key + "\")'><span class='slider'></span></label>";
    html += "<span class='mode-text'>" + String(au ? "AUTO" : "MANUAL") + "</span></div></div>";
  }
  html += "</div>";

  html += "<div class='ip-section'><strong>Device IP Address:</strong><div class='ip-address'>http://" + WiFi.localIP().toString() + "</div></div>";
  html += "</div></body></html>";
  return html;
}

// ==========================================
//   ROUTE HANDLERS
// ==========================================
void handleRoot() { server.send(200, "text/html", getHTML()); }

void handleNotFound() {
  server.send(404, "text/html", "<html><body style='text-align:center;background:linear-gradient(135deg,#667eea 0%,#764ba2 100%);color:white;padding:60px;min-height:100vh;'><h1>404</h1><p>Page not found</p><a href='/' style='color:white;text-decoration:underline;'>Go Back</a></body></html>");
}

// ==========================================
//   SETUP
// ==========================================
void setup() {
  Serial.begin(115200);
  delay(1000);

  Wire.begin(LCD_SDA_PIN, LCD_SCL_PIN);
  lcd.init();
  lcd.backlight();
  lcd.setCursor(0, 0); lcd.print("Ginger Monitor");
  lcd.setCursor(0, 1); lcd.print("Starting up...");

  pinMode(LED_PIN, OUTPUT);
  pinMode(LIGHT_SENSOR_PIN, INPUT);
  digitalWrite(LED_PIN, LOW);
  for (int i = 0; i < 4; i++) {
    pinMode(devs[i].pin, OUTPUT);
    digitalWrite(devs[i].pin, LOW);
  }

  dht.begin();

  Serial.println("\n================================");
  Serial.println("SMART GINGER PLANT MONITOR");
  Serial.println("================================");

  lcd.clear();
  lcd.setCursor(0, 0); lcd.print("DHT22 warm-up..");
  delay(2000);

  float t = dht.readTemperature();
  float h = dht.readHumidity();
  if (!isnan(t) && t > -40.0 && t < 80.0)  { lastValidTemp = t;     temperature = t; lastDHTSuccess = millis(); }
  if (!isnan(h) && h >= 0.0 && h <= 100.0) { lastValidHumidity = h; humidity    = h; }
  Serial.print("DHT22 startup  Temp: "); Serial.print(t);
  Serial.print(" C   Humidity: ");       Serial.print(h); Serial.println(" %");

  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("T:"); lcd.print(String(t, 1)); lcd.print((char)223);
  lcd.print("C H:"); lcd.print(String((int)h)); lcd.print("%");
  lcd.setCursor(0, 1); lcd.print("Connecting WiFi.");

  Serial.print("WiFi: "); Serial.println(ssid);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(ssid, password);
  int attempts = 0;
  while (WiFi.status() != WL_CONNECTED && attempts < 30) {
    delay(500); Serial.print("."); attempts++;
    lcd.setCursor(attempts % 16, 1);
    lcd.print(".");
  }
  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("WiFi Connected!");
    Serial.print("IP: http://"); Serial.println(WiFi.localIP());

    lcd.clear();
    lcd.setCursor(0, 0); lcd.print("WiFi Connected!");
    lcd.setCursor(0, 1); lcd.print(WiFi.localIP().toString());
    delay(2000);

    digitalWrite(LED_PIN, HIGH); delay(200);
    digitalWrite(LED_PIN, LOW);  delay(200);
    digitalWrite(LED_PIN, HIGH); delay(200);
    digitalWrite(LED_PIN, LOW);

    Serial.println("Pushing initial data to Firebase...");
    soilMoisture = readSoilMoisture();
    soilPercent  = constrain(map(soilMoisture, SOIL_MOISTURE_MAX, SOIL_MOISTURE_MIN, 0, 100), 0, 100);
    readLightSensor();
    pushSensorData();
    pushDeviceStates();
  } else {
    Serial.println("WiFi Failed!");
    lcd.clear();
    lcd.setCursor(0, 0); lcd.print("WiFi FAILED!");
    lcd.setCursor(0, 1); lcd.print("Check credentials");
    delay(2000);
  }

  // Local web server routes
  server.on("/", HTTP_GET, handleRoot);
  for (int i = 0; i < 4; i++) {
    String base = String("/") + devs[i].key;
    server.on(base + "/on", HTTP_POST, [i]() {
      *devs[i].autoMode = false;
      setDevice(devs[i], true);
      server.send(200, "text/plain", "OK");
    });
    server.on(base + "/off", HTTP_POST, [i]() {
      *devs[i].autoMode = false;
      setDevice(devs[i], false);
      server.send(200, "text/plain", "OK");
    });
    server.on(base + "/mode", HTTP_POST, [i]() {
      *devs[i].autoMode = !*devs[i].autoMode;
      devicesDirty = true;
      server.send(200, "text/plain", "OK");
    });
  }
  server.onNotFound(handleNotFound);
  server.begin();

  Serial.println("Web server started!");
  Serial.println("================================\n");

  updateLCD();
  lastLCDUpdate = millis();
}

// ==========================================
//   LOOP
// ==========================================
void loop() {
  server.handleClient();

  readSensors();
  autoControl();

  unsigned long now = millis();

  if (now - lastLCDUpdate >= LCD_SCREEN_INTERVAL) {
    lastLCDUpdate = now;
    updateLCD();
  }

  // Sensor data every 30 s
  if (now - lastFirebasePush >= FIREBASE_SENSOR_INTERVAL) {
    lastFirebasePush = now;
    pushSensorData();
    server.handleClient();
    pushDeviceStates();
  }

  // Device state changed (auto control, local page, or Firebase command) -> sync quickly
  if (devicesDirty && now - lastDevicePush >= DEVICE_PUSH_MIN_GAP) {
    pushDeviceStates();
  }

  // Commands from the web dashboard
  if (now - lastCommandCheck >= FIREBASE_COMMAND_INTERVAL) {
    lastCommandCheck = now;
    checkFirebaseCommands();
  }

  // WiFi reconnect
  static unsigned long lastReconnectAttempt = 0;
  if (WiFi.status() != WL_CONNECTED && now - lastReconnectAttempt >= 5000) {
    lastReconnectAttempt = now;
    Serial.println("WiFi reconnecting...");
    WiFi.reconnect();
  }
}
