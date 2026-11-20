#include <WiFi.h>
#include <WebServer.h>
#include <ThingSpeak.h>
#include <DHT.h>

// ==========================================
// 1. PIN CONFIGURATIONS
// ==========================================
#define SOIL_PIN        34   // Analog input pin (ADC1)
#define DHTPIN          4    // Digital pin for DHT11 / DHT22
#define DHTTYPE         DHT11
#define FLOW_PIN        27   // Interrupt pin for Flow Sensor (e.g. YF-S201)
#define PUMP_PIN        26   // Relay control pin for Pump

// Relay configuration: Most 5V relay modules are ACTIVE-LOW
#define RELAY_ON        LOW
#define RELAY_OFF       HIGH

// ==========================================
// 2. NETWORK & THINGSPEAK CREDENTIALS
// ==========================================
// Home Wi-Fi credentials
const char* ssid = "Faijul";
const char* password = "Imaaya321";

// ESP32 Offline Hotspot / Access Point credentials (for local phone control)
const char* ap_ssid = "SmartIrrigation_AP";
const char* ap_password = "12345678";

// ThingSpeak credentials
unsigned long channelID = 3521768;
const char* writeAPIKey = "2Z7N8Q6R030OFF3H";

// [IMPORTANT] Replace with your ThingSpeak READ API Key (Found under: Channel -> API Keys -> Read API Keys)
const char* readAPIKey = "LPNRWPA78YIHQBIH";

// ThingSpeak Fields Mapping:
// Field 1: Soil Moisture (%)
// Field 2: Temperature (°C)
// Field 3: Humidity (%)
// Field 4: Flow Rate (L/min)
// Field 5: Total Water (L)
// Field 6: Pump Status (1 = ON, 0 = OFF) -> Tracks actual pump status (as shown in your chart)
// Field 7: Control Mode (1 = AUTO, 0 = MANUAL)
// Field 8: Remote Command from User (1 = Pump ON, 0 = Pump OFF, 2 = Switch to AUTO)
const unsigned int COMMAND_FIELD = 8;

// ==========================================
// 3. CALIBRATION & THRESHOLDS
// ==========================================
const int DRY_VALUE = 2650;  // Raw ADC value for 0% moisture
const int WET_VALUE = 1172;  // Raw ADC value for 100% moisture

const int SOIL_DRY_THRESHOLD = 30; // In AUTO mode: Pump turns ON below this %
const int SOIL_WET_THRESHOLD = 65; // In AUTO mode: Pump turns OFF above this %

// Flow sensor calibration factor (7.5 pulses per sec = 1 L/min for YF-S201)
const float flowCalibrationFactor = 7.5;

// ==========================================
// 4. GLOBAL OBJECTS & STATE
// ==========================================
DHT dht(DHTPIN, DHTTYPE);
WiFiClient client;
WebServer server(80);

enum Mode { AUTO, MANUAL };
Mode controlMode = AUTO;
bool pumpStatus = false;

// Sensor Readings
float temperature = 0.0;
float humidity = 0.0;
int soilRaw = 0;
int soilMoisture = 0;

// Flow Tracking
volatile unsigned long pulseCount = 0;
float flowRate = 0.00;
float totalWater = 0.000;
unsigned long oldFlowTime = 0;

// Timing
unsigned long lastLogTime = 0;
const unsigned long logInterval = 5000; // Print Serial Monitor log every 5 seconds

// ThingSpeak Free Tier requires 15 seconds between requests.
// We alternate: Read Remote Command -> Wait 15s -> Upload Data -> Wait 15s -> Repeat.
unsigned long lastThingSpeakTime = 0;
const unsigned long thingspeakInterval = 15000; // 15 seconds
enum ThingSpeakStep { STEP_READ_COMMAND, STEP_UPLOAD_DATA };
ThingSpeakStep nextStep = STEP_READ_COMMAND;

String thingspeakStatus = "NOT UPLOADED / FAILED";
int lastReceivedCommand = -1;

// ==========================================
// 5. INTERRUPT SERVICE ROUTINE FOR FLOW
// ==========================================
void IRAM_ATTR pulseCounter() {
  pulseCount++;
}

// ==========================================
// 6. HARDWARE CONTROL HELPERS
// ==========================================
int readSoilRaw() {
  long total = 0;
  const int samples = 10;
  for (int i = 0; i < samples; i++) {
    total += analogRead(SOIL_PIN);
    delay(5);
  }
  return total / samples;
}

int calculateMoisture(int raw) {
  int moisture = map(raw, DRY_VALUE, WET_VALUE, 0, 100);
  return constrain(moisture, 0, 100);
}

void setPump(bool state) {
  pumpStatus = state;
  digitalWrite(PUMP_PIN, state ? RELAY_ON : RELAY_OFF);
}

// ==========================================
// 7. REAL-TIME OFFLINE WEB DASHBOARD (192.168.4.1)
// ==========================================

// JSON API endpoint for live background polling
void handleData() {
  String json = "{";
  json += "\"temp\":\"" + String(temperature, 2) + "\",";
  json += "\"humidity\":\"" + String(humidity, 2) + "\",";
  json += "\"moisture\":" + String(soilMoisture) + ",";
  json += "\"raw\":" + String(soilRaw) + ",";
  json += "\"flow\":\"" + String(flowRate, 2) + "\",";
  json += "\"total\":\"" + String(totalWater, 3) + "\",";
  json += "\"pump\":\"" + String(pumpStatus ? "ON" : "OFF") + "\",";
  json += "\"mode\":\"" + String(controlMode == AUTO ? "AUTO" : "MANUAL") + "\"";
  json += "}";
  server.send(200, "application/json", json);
}

void handleRoot() {
  String html = "<!DOCTYPE html><html><head><meta name='viewport' content='width=device-width, initial-scale=1'>";
  html += "<title>Smart Irrigation Control</title>";
  html += "<style>";
  html += "body{font-family:-apple-system,BlinkMacSystemFont,'Segoe UI',Roboto,sans-serif;text-align:center;background:#f0f2f5;margin:0;padding:20px;}";
  html += ".card{background:#ffffff;padding:25px;margin:auto;max-width:420px;border-radius:14px;box-shadow:0 8px 24px rgba(0,0,0,0.08);}";
  html += "h2{color:#1a1a1a;margin-top:0;}";
  html += ".grid{display:grid;grid-template-columns:1fr 1fr;gap:12px;margin:20px 0;}";
  html += ".box{background:#f8f9fa;padding:12px;border-radius:8px;border:1px solid #e9ecef;}";
  html += ".box-label{font-size:12px;color:#6c757d;text-transform:uppercase;font-weight:bold;}";
  html += ".box-value{font-size:20px;font-weight:bold;color:#212529;margin-top:4px;}";
  html += ".status-row{display:flex;justify-content:space-between;align-items:center;padding:10px 14px;background:#f8f9fa;border-radius:8px;margin-bottom:10px;}";
  html += ".badge{padding:6px 12px;border-radius:20px;font-size:14px;font-weight:bold;}";
  html += ".badge-on{background:#d4edda;color:#155724;} .badge-off{background:#f8d7da;color:#721c24;}";
  html += ".badge-auto{background:#cce5ff;color:#004085;} .badge-manual{background:#fff3cd;color:#856404;}";
  html += ".btn{display:block;width:100%;padding:12px;margin:8px 0;color:white;border:none;border-radius:8px;font-size:16px;font-weight:bold;cursor:pointer;transition:0.2s;}";
  html += ".btn-mode{background:#007bff;} .btn-on{background:#28a745;} .btn-off{background:#dc3545;}";
  html += ".btn:active{opacity:0.8;}";
  html += "</style>";

  // Real-time JavaScript AJAX loop (Every 1.5 seconds)
  html += "<script>";
  html += "function updateLive() {";
  html += "  fetch('/data')";
  html += "    .then(r => r.json())";
  html += "    .then(d => {";
  html += "      document.getElementById('temp').innerText = d.temp + ' °C';";
  html += "      document.getElementById('hum').innerText = d.humidity + ' %';";
  html += "      document.getElementById('moist').innerText = d.moisture + ' %';";
  html += "      document.getElementById('raw').innerText = d.raw;";
  html += "      document.getElementById('flow').innerText = d.flow + ' L/m';";
  html += "      document.getElementById('total').innerText = d.total + ' L';";
  html += "      let p = document.getElementById('pump');";
  html += "      p.innerText = d.pump;";
  html += "      p.className = 'badge ' + (d.pump === 'ON' ? 'badge-on' : 'badge-off');";
  html += "      let m = document.getElementById('mode');";
  html += "      m.innerText = d.mode;";
  html += "      m.className = 'badge ' + (d.mode === 'AUTO' ? 'badge-auto' : 'badge-manual');";
  html += "      document.getElementById('manual-panel').style.display = (d.mode === 'MANUAL') ? 'block' : 'none';";
  html += "    }).catch(e => console.log(e));";
  html += "}";
  html += "setInterval(updateLive, 1500);"; // Poll every 1.5s
  html += "function sendAction(url) {";
  html += "  fetch(url + '?ajax=1').then(() => updateLive());";
  html += "}";
  html += "</script></head><body>";

  html += "<div class='card'>";
  html += "<h2>Smart Irrigation</h2>";

  html += "<div class='grid'>";
  html += "  <div class='box'><div class='box-label'>Temperature</div><div id='temp' class='box-value'>" + String(temperature, 2) + " &deg;C</div></div>";
  html += "  <div class='box'><div class='box-label'>Humidity</div><div id='hum' class='box-value'>" + String(humidity, 2) + " %</div></div>";
  html += "  <div class='box'><div class='box-label'>Soil Moisture</div><div id='moist' class='box-value'>" + String(soilMoisture) + " %</div><small style='color:#6c757d'>Raw: <span id='raw'>" + String(soilRaw) + "</span></small></div>";
  html += "  <div class='box'><div class='box-label'>Flow Rate</div><div id='flow' class='box-value'>" + String(flowRate, 2) + " L/m</div></div>";
  html += "</div>";

  html += "<div class='status-row'><span>Total Water Consumed:</span><strong id='total'>" + String(totalWater, 3) + " L</strong></div>";
  html += "<div class='status-row'><span>Pump State:</span><span id='pump' class='badge " + String(pumpStatus ? "badge-on" : "badge-off") + "'>" + (pumpStatus ? "ON" : "OFF") + "</span></div>";
  html += "<div class='status-row'><span>System Mode:</span><span id='mode' class='badge " + String(controlMode == AUTO ? "badge-auto" : "badge-manual") + "'>" + (controlMode == AUTO ? "AUTO" : "MANUAL") + "</span></div>";

  html += "<button class='btn btn-mode' onclick=\"sendAction('/toggleMode')\">Switch Mode</button>";

  html += "<div id='manual-panel' style='display:" + String(controlMode == MANUAL ? "block" : "none") + ";margin-top:10px;'>";
  html += "  <button class='btn btn-on' onclick=\"sendAction('/pumpOn')\">Turn Pump ON</button>";
  html += "  <button class='btn btn-off' onclick=\"sendAction('/pumpOff')\">Turn Pump OFF</button>";
  html += "</div>";

  html += "</div></body></html>";
  server.send(200, "text/html", html);
}

void handleToggleMode() {
  controlMode = (controlMode == AUTO) ? MANUAL : AUTO;
  if (server.hasArg("ajax")) {
    server.send(200, "text/plain", "OK");
  } else {
    server.sendHeader("Location", "/");
    server.send(303);
  }
}

void handlePumpOn() {
  if (controlMode == MANUAL) setPump(true);
  if (server.hasArg("ajax")) {
    server.send(200, "text/plain", "OK");
  } else {
    server.sendHeader("Location", "/");
    server.send(303);
  }
}

void handlePumpOff() {
  if (controlMode == MANUAL) setPump(false);
  if (server.hasArg("ajax")) {
    server.send(200, "text/plain", "OK");
  } else {
    server.sendHeader("Location", "/");
    server.send(303);
  }
}

// ==========================================
// 8. SETUP
// ==========================================
void setup() {
  Serial.begin(115200);
  delay(1000);

  analogReadResolution(12);

  pinMode(PUMP_PIN, OUTPUT);
  setPump(false); // Pump initially OFF

  pinMode(FLOW_PIN, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(FLOW_PIN), pulseCounter, FALLING);

  dht.begin();

  // Dual Wi-Fi mode: SoftAP (Local Hotspot) + Station (Home Wi-Fi)
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(ap_ssid, ap_password);

  // Connect to home Wi-Fi in background (non-blocking)
  WiFi.begin(ssid, password);

  // Set 2000ms socket timeout so ThingSpeak network requests never freeze the web server
  client.setTimeout(2000);
  ThingSpeak.begin(client);

  // Setup Web Server routes
  server.on("/", handleRoot);
  server.on("/data", handleData); // Live JSON streaming endpoint
  server.on("/toggleMode", handleToggleMode);
  server.on("/pumpOn", handlePumpOn);
  server.on("/pumpOff", handlePumpOff);
  server.begin();

  oldFlowTime = millis();
}

// ==========================================
// 9. MAIN LOOP
// ==========================================
void loop() {
  server.handleClient();

  unsigned long currentMillis = millis();

  // -------- 1. CALCULATE WATER FLOW (Every 1 second) --------
  if (currentMillis - oldFlowTime >= 1000) {
    detachInterrupt(digitalPinToInterrupt(FLOW_PIN));

    float durationSec = (currentMillis - oldFlowTime) / 1000.0;
    flowRate = ((1000.0 / (currentMillis - oldFlowTime)) * pulseCount) / flowCalibrationFactor;
    
    // Accumulate total liters
    float flowLitres = (flowRate / 60.0) * durationSec;
    totalWater += flowLitres;

    pulseCount = 0;
    oldFlowTime = currentMillis;
    attachInterrupt(digitalPinToInterrupt(FLOW_PIN), pulseCounter, FALLING);
  }

  // -------- 2. SENSOR ACQUISITION --------
  soilRaw = readSoilRaw();
  soilMoisture = calculateMoisture(soilRaw);

  float t = dht.readTemperature();
  float h = dht.readHumidity();
  if (!isnan(t)) temperature = t;
  if (!isnan(h)) humidity = h;

  // -------- 3. AUTO IRRIGATION LOGIC --------
  if (controlMode == AUTO) {
    if (soilMoisture <= SOIL_DRY_THRESHOLD) {
      setPump(true);
    } else if (soilMoisture >= SOIL_WET_THRESHOLD) {
      setPump(false);
    }
  }

  // -------- 4. SERIAL MONITOR LOG DISPLAY --------
  if (currentMillis - lastLogTime >= logInterval) {
    lastLogTime = currentMillis;

    bool isWifiConnected = (WiFi.status() == WL_CONNECTED);

    Serial.println("       SMART IRRIGATION SYSTEM");
    Serial.println("======================================");
    Serial.println("SENSOR INFORMATION");
    Serial.printf("Temperature: %.2f C\n", temperature);
    Serial.printf("Humidity: %.2f %%\n", humidity);
    Serial.printf("Soil Raw: %d\n", soilRaw);
    Serial.printf("Soil Moisture: %d %%\n", soilMoisture);
    Serial.println();
    Serial.println("WATER FLOW INFORMATION");
    Serial.printf("Flow Rate: %.2f L/min\n", flowRate);
    Serial.printf("Total Water: %.3f L\n", totalWater);
    Serial.println();
    Serial.println("PUMP INFORMATION");
    Serial.print("Pump Status: ");
    Serial.println(pumpStatus ? "ON" : "OFF");
    Serial.print("Control Mode: ");
    Serial.println(controlMode == AUTO ? "AUTO" : "MANUAL");
    Serial.println();
    Serial.println("NETWORK INFORMATION");
    Serial.print("Offline AP: ");
    Serial.println(WiFi.softAPIP());
    Serial.print("Internet WiFi: ");
    Serial.println(isWifiConnected ? "CONNECTED" : "DISCONNECTED");
    Serial.print("Home WiFi IP: ");
    Serial.println(isWifiConnected ? WiFi.localIP().toString() : "NOT AVAILABLE");
    Serial.print("ThingSpeak: ");
    Serial.println(thingspeakStatus);
    Serial.println();
  }

  // -------- 5. THINGSPEAK BI-DIRECTIONAL COMMUNICATION --------
  // Interleaved schedule: Read command -> wait 15s -> Upload data -> wait 15s.
  // This guarantees full compliance with ThingSpeak's 15s rate limit without conflicts.
  if (currentMillis - lastThingSpeakTime >= thingspeakInterval) {
    lastThingSpeakTime = currentMillis;

    if (WiFi.status() == WL_CONNECTED) {

      if (nextStep == STEP_READ_COMMAND) {
        // --- STEP A: READ REMOTE COMMAND (Field 8) ---
        int cmd = ThingSpeak.readIntField(channelID, COMMAND_FIELD, readAPIKey);
        int readStatus = ThingSpeak.getLastReadStatus();

        if (readStatus == 200) {
          if (cmd != lastReceivedCommand) {
            lastReceivedCommand = cmd;
            if (cmd == 1) {
              controlMode = MANUAL;
              setPump(true);
              Serial.println(">>> Remote Command Accepted: Pump ON (MANUAL)");
            } else if (cmd == 0) {
              controlMode = MANUAL;
              setPump(false);
              Serial.println(">>> Remote Command Accepted: Pump OFF (MANUAL)");
            } else if (cmd == 2) {
              controlMode = AUTO;
              Serial.println(">>> Remote Command Accepted: Switched to AUTO Mode");
            }
          }
        }
        nextStep = STEP_UPLOAD_DATA; // Next turn: upload sensor data

      } else if (nextStep == STEP_UPLOAD_DATA) {
        // --- STEP B: UPLOAD SENSORS & REAL PUMP STATUS ---
        ThingSpeak.setField(1, soilMoisture);
        ThingSpeak.setField(2, temperature);
        ThingSpeak.setField(3, humidity);
        ThingSpeak.setField(4, flowRate);
        ThingSpeak.setField(5, totalWater);
        ThingSpeak.setField(6, pumpStatus ? 1 : 0);          // Field 6 = Actual Pump Status (0/1)
        ThingSpeak.setField(7, controlMode == AUTO ? 1 : 0); // Field 7 = Control Mode (1=AUTO, 0=MANUAL)

        int writeResponse = ThingSpeak.writeFields(channelID, writeAPIKey);
        if (writeResponse == 200) {
          thingspeakStatus = "SUCCESS / UPLOADED";
        } else {
          thingspeakStatus = "NOT UPLOADED / FAILED";
        }
        nextStep = STEP_READ_COMMAND; // Next turn: read remote command
      }

    } else {
      thingspeakStatus = "NOT UPLOADED / FAILED";
      WiFi.reconnect(); // Attempt Wi-Fi reconnection in background
    }
  }
}
