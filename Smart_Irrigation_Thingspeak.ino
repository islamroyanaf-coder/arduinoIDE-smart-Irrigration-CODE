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
#define FLOW_PIN        27   // Interrupt pin for YFS401 Flow Sensor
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

// [IMPORTANT] ThingSpeak READ API Key
const char* readAPIKey = "LPNRWPA78YIHQBIH";

// ThingSpeak Fields Mapping:
// Field 1: Soil Moisture (%)
// Field 2: Temperature (°C)
// Field 3: Humidity (%)
// Field 4: Flow Rate (L/min)
// Field 5: Total Water (L)
// Field 6: Pump Status (1 = ON, 0 = OFF)
// Field 7: Soil Sensor Raw ADC (1172 = Wet, 2650 = Dry)
// Field 8: Remote Command / Target Dose Pulses
const unsigned int COMMAND_FIELD = 8;

// ==========================================
// 3. CALIBRATION & PRECISION DOSE SETTINGS
// ==========================================
const int DRY_VALUE = 2650;  // Raw ADC value for 0% moisture
const int WET_VALUE = 1172;  // Raw ADC value for 100% moisture

const int SOIL_DRY_THRESHOLD = 30; // In AUTO mode: Trigger dose below this %

// YFS401 Flow sensor calibration factor:
// 5.88 pulses per mL (5,880 pulses per Liter)
const float flowCalibrationFactor = 5.88;

// Precision Dosing State
volatile unsigned long dosePulseCounter = 0;
volatile unsigned long targetDosePulses = 882; // Default: 150 mL (Tomato Seedling)
volatile bool isDosingActive = false;
volatile unsigned long lastFlowInterruptMicros = 0; // Debounce filter against relay/motor noise
unsigned long doseStartTime = 0;                    // Safety cutoff timer

// Dose & Soak Cooldown: 15 seconds soak period between auto doses
unsigned long lastDoseTime = 0;
const unsigned long soakInterval = 15000; // 15 seconds in milliseconds

// ThingSpeak Remote Command Coordination
unsigned long lastCommandTime = 0;
bool needToClearCommand = false;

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
// Alternates: Read Remote Command -> Wait 15s -> Upload Data -> Wait 15s.
unsigned long lastThingSpeakTime = 0;
const unsigned long thingspeakInterval = 15000; // 15 seconds
enum ThingSpeakStep { STEP_READ_COMMAND, STEP_UPLOAD_DATA };
ThingSpeakStep nextStep = STEP_READ_COMMAND;

String thingspeakStatus = "NOT UPLOADED / FAILED";
int lastReceivedCommand = -1;

// ==========================================
// 5. FLOW SENSOR INTERRUPT (PRECISION CUTOFF + DEBOUNCE)
// ==========================================
void IRAM_ATTR pulseCounter() {
  // 1. Physical gating: Water ONLY flows when the DC pump is actually powered ON
  if (!pumpStatus && !isDosingActive) return;

  unsigned long nowMicros = micros();
  // 2. Tuned for DC 3V-6V Mini Submersible Pump (1.33 to 2.0 L/min):
  // Real water pulses arrive every 5.1 ms to 7.7 ms.
  // A 3500 µs filter cleanly allows up to 2.91 L/min while rejecting 100% of brush noise.
  if (nowMicros - lastFlowInterruptMicros >= 3500) {
    // 3. Glitch Filter: Motor brush micro-arcs vanish in <1 µs. Real Hall turbine holds pin LOW for >2 ms.
    if (digitalRead(FLOW_PIN) == LOW) {
      lastFlowInterruptMicros = nowMicros;
      pulseCount++;
      
      // Instant hardware cutoff when target pulse limit is reached
      if (isDosingActive) {
        dosePulseCounter++;
        if (dosePulseCounter >= targetDosePulses) {
          digitalWrite(PUMP_PIN, RELAY_OFF);
          pumpStatus = false;
          isDosingActive = false;
        }
      }
    }
  }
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

void startDose(unsigned long pulses) {
  targetDosePulses = pulses;
  dosePulseCounter = 0;
  isDosingActive = true;
  doseStartTime = millis();
  lastDoseTime = millis();
  setPump(true);
  Serial.printf(">>> DOSE STARTED: Target = %lu pulses (~%.1f mL)\n", pulses, pulses / flowCalibrationFactor);
}

// ==========================================
// 7. REAL-TIME OFFLINE WEB DASHBOARD (192.168.4.1)
// ==========================================
void handleData() {
  String json = "{";
  json += "\"temp\":\"" + String(temperature, 2) + "\",";
  json += "\"humidity\":\"" + String(humidity, 2) + "\",";
  json += "\"moisture\":" + String(soilMoisture) + ",";
  json += "\"raw\":" + String(soilRaw) + ",";
  json += "\"flow\":\"" + String(flowRate, 2) + "\",";
  json += "\"total\":\"" + String(totalWater, 3) + "\",";
  json += "\"pump\":\"" + String(pumpStatus ? "ON" : "OFF") + "\",";
  json += "\"mode\":\"" + String(controlMode == AUTO ? "AUTO" : "MANUAL") + "\",";
  json += "\"dosing\":" + String(isDosingActive ? "true" : "false") + ",";
  json += "\"dose_pulses\":" + String(dosePulseCounter) + ",";
  json += "\"target_pulses\":" + String(targetDosePulses);
  json += "}";
  server.send(200, "application/json", json);
}

void handleDose() {
  if (server.hasArg("pulses")) {
    unsigned long p = server.arg("pulses").toInt();
    if (p > 0) {
      startDose(p);
      server.send(200, "application/json", "{\"success\":true,\"target_pulses\":" + String(p) + "}");
      return;
    }
  }
  server.send(400, "application/json", "{\"error\":\"Missing or invalid pulses parameter\"}");
}

void handleRoot() {
  String html = "<!DOCTYPE html><html><head><meta name='viewport' content='width=device-width, initial-scale=1'>";
  html += "<title>Smart Irrigation Control</title>";
  html += "<style>";
  html += "body{font-family:-apple-system,BlinkMacSystemFont,'Segoe UI',Roboto,sans-serif;text-align:center;background:#0b0f19;color:#f9fafb;margin:0;padding:20px;}";
  html += ".card{background:#111827;padding:25px;margin:auto;max-width:420px;border-radius:14px;border:1px solid #1f2937;box-shadow:0 8px 24px rgba(0,0,0,0.4);}";
  html += "h2{color:#10b981;margin-top:0;}";
  html += ".grid{display:grid;grid-template-columns:1fr 1fr;gap:12px;margin:20px 0;}";
  html += ".box{background:#1f2937;padding:12px;border-radius:8px;border:1px solid #374151;}";
  html += ".box-label{font-size:11px;color:#9ca3af;text-transform:uppercase;font-weight:bold;}";
  html += ".box-value{font-size:20px;font-weight:bold;color:#f9fafb;margin-top:4px;}";
  html += ".status-row{display:flex;justify-content:space-between;align-items:center;padding:10px 14px;background:#1f2937;border-radius:8px;margin-bottom:10px;}";
  html += ".badge{padding:6px 12px;border-radius:20px;font-size:13px;font-weight:bold;}";
  html += ".badge-on{background:#065f46;color:#34d399;} .badge-off{background:#374151;color:#9ca3af;}";
  html += ".badge-auto{background:#1e3a8a;color:#93c5fd;} .badge-manual{background:#78350f;color:#fde047;}";
  html += ".btn{display:block;width:100%;padding:12px;margin:8px 0;color:white;border:none;border-radius:8px;font-size:15px;font-weight:bold;cursor:pointer;transition:0.2s;}";
  html += ".btn-mode{background:#2563eb;} .btn-on{background:#10b981;} .btn-off{background:#ef4444;}";
  html += "</style>";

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
  html += "      if (d.dosing) {";
  html += "        let curMl = (d.dose_pulses / 5.88).toFixed(0);";
  html += "        let totMl = (d.target_pulses / 5.88).toFixed(0);";
  html += "        p.innerText = 'DOSING: ' + curMl + ' / ' + totMl + ' mL (' + d.dose_pulses + ' p) 💦';";
  html += "      } else {";
  html += "        p.innerText = d.pump;";
  html += "      }";
  html += "      p.className = 'badge ' + (d.pump === 'ON' ? 'badge-on' : 'badge-off');";
  html += "      let m = document.getElementById('mode');";
  html += "      m.innerText = d.mode;";
  html += "      m.className = 'badge ' + (d.mode === 'AUTO' ? 'badge-auto' : 'badge-manual');";
  html += "      document.getElementById('manual-panel').style.display = (d.mode === 'MANUAL') ? 'block' : 'none';";
  html += "    }).catch(e => console.log(e));";
  html += "}";
  html += "setInterval(updateLive, 1500);";
  html += "function sendAction(url) { fetch(url + '?ajax=1').then(() => updateLive()); }";
  html += "</script></head><body>";

  html += "<div class='card'>";
  html += "<h2>Smart Irrigation</h2>";

  html += "<div class='grid'>";
  html += "  <div class='box'><div class='box-label'>Temperature</div><div id='temp' class='box-value'>" + String(temperature, 2) + " &deg;C</div></div>";
  html += "  <div class='box'><div class='box-label'>Humidity</div><div id='hum' class='box-value'>" + String(humidity, 2) + " %</div></div>";
  html += "  <div class='box'><div class='box-label'>Soil Moisture</div><div id='moist' class='box-value'>" + String(soilMoisture) + " %</div><small style='color:#9ca3af'>Raw: <span id='raw'>" + String(soilRaw) + "</span></small></div>";
  html += "  <div class='box'><div class='box-label'>Flow Rate</div><div id='flow' class='box-value'>" + String(flowRate, 2) + " L/m</div></div>";
  html += "</div>";

  html += "<div class='status-row'><span>Total Water:</span><strong id='total'>" + String(totalWater, 3) + " L</strong></div>";
  html += "<div class='status-row'><span>Pump State:</span><span id='pump' class='badge " + String(pumpStatus ? "badge-on" : "badge-off") + "'>" + (pumpStatus ? "ON" : "OFF") + "</span></div>";
  html += "<div class='status-row'><span>Mode:</span><span id='mode' class='badge " + String(controlMode == AUTO ? "badge-auto" : "badge-manual") + "'>" + (controlMode == AUTO ? "AUTO" : "MANUAL") + "</span></div>";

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
  if (controlMode == AUTO) lastDoseTime = 0; // Immediate check of dry soil
  if (server.hasArg("ajax")) server.send(200, "text/plain", "OK");
  else { server.sendHeader("Location", "/"); server.send(303); }
}

void handlePumpOn() {
  if (controlMode == MANUAL) { isDosingActive = false; setPump(true); }
  if (server.hasArg("ajax")) server.send(200, "text/plain", "OK");
  else { server.sendHeader("Location", "/"); server.send(303); }
}

void handlePumpOff() {
  if (controlMode == MANUAL) { isDosingActive = false; setPump(false); }
  if (server.hasArg("ajax")) server.send(200, "text/plain", "OK");
  else { server.sendHeader("Location", "/"); server.send(303); }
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
  server.on("/data", handleData);
  server.on("/dose", handleDose); // Precision Dose trigger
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

  // -------- 1. CALCULATE WATER FLOW (Every 1 second, Atomic) --------
  if (currentMillis - oldFlowTime >= 1000) {
    noInterrupts();
    unsigned long currentPulses = pulseCount;
    pulseCount = 0;
    interrupts();

    float durationSec = (currentMillis - oldFlowTime) / 1000.0;
    
    // Physical Gate: Water can only flow if the pump is actually running
    if (pumpStatus || isDosingActive) {
      // YFS401: Pulses / (durationSec * 5.88 pulses/mL) * 60 mL/min -> L/min
      flowRate = ((float)currentPulses / durationSec) / flowCalibrationFactor * (60.0 / 1000.0);
      
      // Accumulate total liters
      float flowLitres = (float)currentPulses / (flowCalibrationFactor * 1000.0);
      totalWater += flowLitres;
    } else {
      flowRate = 0.00; // Pump is OFF -> Flow rate is 0.00 L/min (eliminates floating pin noise)
    }

    oldFlowTime = currentMillis;
  }

  // Safety Cutoff: If pump has been dosing for > 45 seconds, force cutoff (pipe dry / sensor stuck)
  if (isDosingActive && (currentMillis - doseStartTime >= 45000)) {
    isDosingActive = false;
    setPump(false);
    Serial.println(">>> SAFETY CUTOFF: Dose active for 45s without reaching target pulses. Pump stopped.");
  }

  // Live Dose Progress Log: Prints every 500ms while pump is actively dosing
  static unsigned long lastDoseProgressLog = 0;
  if (isDosingActive && (currentMillis - lastDoseProgressLog >= 500)) {
    lastDoseProgressLog = currentMillis;
    Serial.printf(">>> DOSING WATER: %lu / %lu pulses (~%.1f / %.1f mL) | Current Flow: %.2f L/min\n",
                  dosePulseCounter, targetDosePulses,
                  dosePulseCounter / flowCalibrationFactor,
                  targetDosePulses / flowCalibrationFactor,
                  flowRate);
  }

  // -------- 2. SENSOR ACQUISITION --------
  soilRaw = readSoilRaw();
  soilMoisture = calculateMoisture(soilRaw);

  float t = dht.readTemperature();
  float h = dht.readHumidity();
  if (!isnan(t)) temperature = t;
  if (!isnan(h)) humidity = h;

  // -------- 3. DOSE & SOAK AUTO IRRIGATION LOGIC --------
  if (controlMode == AUTO) {
    // If currently dosing, stop early if soil moisture hits wet threshold (>= 65%)
    if (isDosingActive && soilMoisture >= 65) {
      isDosingActive = false;
      setPump(false);
      Serial.println(">>> AUTO: Soil Wet (>=65%). Stopping dose early.");
    }

    // Start a new dose: soil dry AND not currently dosing AND soak cooldown passed
    if (!isDosingActive && soilMoisture <= SOIL_DRY_THRESHOLD) {
      if (lastDoseTime == 0 || (currentMillis - lastDoseTime >= soakInterval)) {
        Serial.printf(">>> AUTO: Soil Dry (%d%%). Dosing target %lu pulses (~%.1f mL)...\n",
                      soilMoisture, targetDosePulses, targetDosePulses / flowCalibrationFactor);
        startDose(targetDosePulses);
      }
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
    Serial.printf("Dosing Active: %s (Pulses: %lu / %lu)\n",
                  isDosingActive ? "YES" : "NO", dosePulseCounter, targetDosePulses);
    Serial.println();
    Serial.println("PUMP INFORMATION");
    Serial.print("Pump Status: ");
    Serial.println(pumpStatus ? "ON" : "OFF");
    Serial.print("Control Mode: ");
    Serial.println(controlMode == AUTO ? "AUTO (Dose & Soak)" : "MANUAL");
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
  if (currentMillis - lastThingSpeakTime >= thingspeakInterval) {
    lastThingSpeakTime = currentMillis;

    if (WiFi.status() == WL_CONNECTED) {

      if (nextStep == STEP_READ_COMMAND) {
        // --- STEP A: READ REMOTE COMMAND / TARGET DOSE (Field 8) ---
        int cmd = ThingSpeak.readIntField(channelID, COMMAND_FIELD, readAPIKey);
        int readStatus = ThingSpeak.getLastReadStatus();

        if (readStatus == 200) {
          // Re-arm command if pump is idle and >= 20s elapsed since last execution
          if (!isDosingActive && !pumpStatus && (currentMillis - lastCommandTime >= 20000)) {
            lastReceivedCommand = -1;
          }

          if (cmd != lastReceivedCommand && cmd != 99 && cmd != -1) {
            lastReceivedCommand = cmd;
            lastCommandTime = currentMillis;
            needToClearCommand = true;

            if (cmd == 1) {
              isDosingActive = false;
              controlMode = MANUAL;
              setPump(true);
              Serial.println(">>> Remote Command Accepted: Continuous Pump ON (MANUAL)");
            } else if (cmd == 0) {
              isDosingActive = false;
              controlMode = MANUAL;
              setPump(false);
              Serial.println(">>> Remote Command Accepted: Force Pump OFF (MANUAL)");
            } else if (cmd == 2) {
              controlMode = AUTO;
              lastDoseTime = 0; // Reset soak cooldown so AUTO mode immediately evaluates dry soil
              Serial.println(">>> Remote Command Accepted: Switched to AUTO Mode (Dose & Soak - Ready)");
            } else if (cmd >= 100) {
              // Targeted Pulse Count Dose (e.g. 823 pulses for Chili 140 mL)
              // Updates targetDosePulses so subsequent auto cycles also use this crop's dose
              targetDosePulses = cmd;
              Serial.printf(">>> Remote Target Dose Received: %d pulses (~%.1f mL)\n", cmd, cmd / flowCalibrationFactor);
              startDose(cmd);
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
        ThingSpeak.setField(6, pumpStatus ? 1 : 0);          // Field 6 = Pump Status (0/1)
        ThingSpeak.setField(7, soilRaw);                     // Field 7 = Soil Sensor Raw ADC (1172=Wet, 2650=Dry)

        // Reset Field 8 to 99 (IDLE) so the exact same command can be executed again
        if (needToClearCommand) {
          ThingSpeak.setField(8, 99);
          needToClearCommand = false;
        }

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
