#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>

// --- I2C LCD Pins (Unchanged) ---
#define LCD_SDA 16
#define LCD_SCL 17
// Change 0x27 to 0x3F if your LCD screen stays blank
LiquidCrystal_I2C lcd(0x27, 16, 2);

// --- L298N Motor Driver Pins (Unchanged) ---
#define IN1 26  // Left Motor Forward
#define IN2 27  // Left Motor Backward
#define IN3 14  // Right Motor Forward
#define IN4 12  // Right Motor Backward

// --- 2-Channel Relay Pins (Active HIGH for BC547, Unchanged) ---
#define RELAY_VACUUM 23
#define RELAY_PUMP   22

// --- Physical Push Button Pin (Manual / Auto Toggle, Unchanged) ---
#define MODE_BUTTON  13

// --- 4x Ultrasonic Sensor Pins (Unchanged) ---
#define TRIG_FRONT 5
#define ECHO_FRONT 18
#define TRIG_LEFT  19
#define ECHO_LEFT  21
#define TRIG_RIGHT 32
#define ECHO_RIGHT 33
#define TRIG_BACK  25
#define ECHO_BACK  4

// --- ESP32 Self-Hotspot & Static IP ---
const char* ap_ssid = "FloorCleanBot";
const char* ap_pass = "12345678";

IPAddress local_ip(192, 168, 4, 1);
IPAddress gateway(192, 168, 4, 1);
IPAddress subnet(255, 255, 255, 0);

const byte DNS_PORT = 53;
DNSServer dnsServer;
WebServer server(80);

// Control states
String robotMode = "AUTO";
bool vacuumOn = false;
bool pumpOn = false;
int lastStationCount = 0;

// --- High-Range Ultrasonic Thresholds (Square Chassis) ---
const int FRONT_BACK_DIST = 45; // cm (increased for earlier detection & corner clearance)
const int SIDE_DIST       = 35; // cm

// Sensor mounting offsets (cm) — adjust if a sensor sits inside the chassis edge
const int OFFSET_FRONT = 0;
const int OFFSET_LEFT  = 0;
const int OFFSET_RIGHT = 0;
const int OFFSET_BACK  = 0;

// 2-Wheel Differential Turn Calibration
const int TURN_90_MS  = 450;
const int TURN_180_MS = 850;
const int BACKUP_MS   = 400;

// --- Auto Relay Repeat Cycle (Non-blocking) ---
const unsigned long RELAY_ON_TIME  = 2500;   // 2.5 seconds ON (2–3 sec)
const unsigned long RELAY_OFF_TIME = 60000;  // 1 minute OFF (60,000 ms)
unsigned long lastRelayToggleTime = 0;
bool autoRelayState = false;

// Store live calibrated distances
long distFront = 0, distLeft = 0, distRight = 0, distBack = 0;

// Button debounce variables
bool lastButtonState = HIGH;
unsigned long lastDebounceTime = 0;
const unsigned long debounceDelay = 250;

// LCD refresh timer (updates every 500ms)
unsigned long lastLcdUpdate = 0;
const unsigned long lcdUpdateInterval = 500;

// --- Web Control Page ---
const char* htmlPage = R"rawliteral(
<!DOCTYPE html>
<html>
<head>
  <meta name="viewport" content="width=device-width, initial-scale=1">
  <style>
    body { font-family: Arial; text-align: center; background: #1e1e1e; color: white; margin-top: 20px; }
    button { width: 110px; height: 55px; font-size: 16px; margin: 6px; border: none; border-radius: 8px; cursor: pointer; font-weight: bold; }
    .move { background: #2196F3; color: white; }
    .stop { background: #f44336; color: white; }
    .mode { background: #FF9800; color: black; width: 160px; }
    .relay { background: #4CAF50; color: white; width: 160px; }
    #status { font-size: 18px; color: #4CAF50; margin: 10px 0; }
    #sensors { font-size: 14px; color: #ccc; margin-bottom: 12px; }
  </style>
</head>
<body>
  <h2>Floor Cleaning Robot</h2>
  <p><b>IP: 192.168.4.1</b></p>
  <div id="status">Mode: AUTO</div>
  <div id="sensors">F: -- | L: -- | R: -- | B: --</div>

  <div>
    <button class="move" onclick="send('/F')">Forward</button><br>
    <button class="move" onclick="send('/L')">Left</button>
    <button class="stop" onclick="send('/S')">STOP</button>
    <button class="move" onclick="send('/R')">Right</button><br>
    <button class="move" onclick="send('/B')">Backward</button>
  </div>
  <br>
  <div>
    <button class="mode" onclick="send('/AUTO')">Auto Clean</button>
    <button class="mode" onclick="send('/MANUAL')">Manual Mode</button>
  </div>
  <br>
  <div>
    <button class="relay" onclick="send('/VAC')">Toggle Vacuum</button>
    <button class="relay" onclick="send('/PUMP')">Toggle Pump</button>
  </div>

  <script>
    function send(path) { fetch(path).then(() => updateStatus()); }
    function updateStatus() {
      fetch('/STATUS')
        .then(r => r.text())
        .then(t => {
          let parts = t.split('|');
          document.getElementById('status').innerText = 'Mode: ' + parts[0];
          if (parts.length > 1) document.getElementById('sensors').innerText = parts[1];
        });
    }
    setInterval(updateStatus, 800);
  </script>
</body>
</html>
)rawliteral";

// --- Captive Portal Handler ---
void handleRoot() {
  server.send(200, "text/html", htmlPage);
}

void handleCaptivePortal() {
  server.sendHeader("Location", String("http://") + local_ip.toString() + "/", true);
  server.send(302, "text/plain", "");
}

// --- Relay Helper (Active HIGH for BC547: HIGH = ON, LOW = OFF) ---
void setRelays(bool state) {
  vacuumOn = state;
  pumpOn = state;
  digitalWrite(RELAY_VACUUM, state ? HIGH : LOW);
  digitalWrite(RELAY_PUMP,   state ? HIGH : LOW);
  lastLcdUpdate = 0;
}

// --- Non-blocking Relay Auto-Cycle (2.5s ON, 1 min OFF, repeats forever) ---
void handleAutoRelays() {
  unsigned long now = millis();
  if (autoRelayState) {
    if (now - lastRelayToggleTime >= RELAY_ON_TIME) {
      autoRelayState = false;
      lastRelayToggleTime = now;
      setRelays(false);
      Serial.println("AUTO RELAY -> OFF (waiting 1 min)");
    }
  } else {
    if (now - lastRelayToggleTime >= RELAY_OFF_TIME) {
      autoRelayState = true;
      lastRelayToggleTime = now;
      setRelays(true);
      Serial.println("AUTO RELAY -> ON (for 2.5 sec)");
    }
  }
}

// --- Mode Switch Helpers ---
void startAutoMode() {
  if (robotMode != "AUTO") {
    robotMode = "AUTO";
    autoRelayState = true;
    lastRelayToggleTime = millis();
    setRelays(true);
    Serial.println("AUTO Mode Started -> Relays ON for 2.5 sec");
  }
  lastLcdUpdate = 0;
}

void startManualMode() {
  robotMode = "MANUAL";
  stopRobot();
  autoRelayState = false;
  setRelays(false);
  Serial.println("MANUAL Mode Started -> Stopped & Relays OFF");
  lastLcdUpdate = 0;
}

// --- Monitor Wi-Fi Connect & Disconnect ---
void checkWiFiConnectionChange() {
  int currentStations = WiFi.softAPgetStationNum();
  if (currentStations != lastStationCount) {
    if (currentStations > lastStationCount) {
      Serial.println("Wi-Fi CONNECTED -> Switching to AUTO Mode");
      startAutoMode();
    } else {
      Serial.println("Wi-Fi DISCONNECTED -> Switching to AUTO Mode");
      startAutoMode();
    }
    lastStationCount = currentStations;
  }
}

// --- LCD Display Helper ---
void updateLCD() {
  if (millis() - lastLcdUpdate < lcdUpdateInterval) return;
  lastLcdUpdate = millis();

  lcd.setCursor(0, 0);
  String line1 = robotMode;
  while (line1.length() < 6) line1 += " ";
  line1 += " V:" + String(vacuumOn ? "ON" : "OF") + " P:" + String(pumpOn ? "ON" : "OF");
  lcd.print(line1);

  lcd.setCursor(0, 1);
  long f = min(distFront, 99L);
  long l = min(distLeft, 99L);
  long r = min(distRight, 99L);
  char line2[17];
  snprintf(line2, sizeof(line2), "F:%02ld L:%02ld R:%02ld  ", f, l, r);
  lcd.print(line2);
}

// --- Motor Functions (2-Wheel Differential Drive) ---
void moveForward()  { digitalWrite(IN1, HIGH); digitalWrite(IN2, LOW);  digitalWrite(IN3, HIGH); digitalWrite(IN4, LOW); }
void moveBackward() { digitalWrite(IN1, LOW);  digitalWrite(IN2, HIGH); digitalWrite(IN3, LOW);  digitalWrite(IN4, HIGH); }
void turnLeft()     { digitalWrite(IN1, LOW);  digitalWrite(IN2, HIGH); digitalWrite(IN3, HIGH); digitalWrite(IN4, LOW); }
void turnRight()    { digitalWrite(IN1, HIGH); digitalWrite(IN2, LOW);  digitalWrite(IN3, LOW);  digitalWrite(IN4, HIGH); }
void stopRobot()    { digitalWrite(IN1, LOW);  digitalWrite(IN2, LOW);  digitalWrite(IN3, LOW);  digitalWrite(IN4, LOW); }

// --- Single Raw Ultrasonic Reading ---
long readSingleDistance(int trigPin, int echoPin) {
  digitalWrite(trigPin, LOW);
  delayMicroseconds(2);
  digitalWrite(trigPin, HIGH);
  delayMicroseconds(10);
  digitalWrite(trigPin, LOW);
  long duration = pulseIn(echoPin, HIGH, 25000); // ~4m max range
  if (duration == 0) return 400; // Timeout = wide open space
  return (duration * 0.0343) / 2;
}

// --- Calibrated 3-Sample Average with Noise Filter ---
long getCalibratedDistance(int trigPin, int echoPin, int offsetCm) {
  long sum = 0;
  for (int i = 0; i < 3; i++) {
    sum += readSingleDistance(trigPin, echoPin);
    delay(10);
  }
  long avg = (sum / 3) - offsetCm;
  if (avg < 0) avg = 0;
  return avg;
}

void scanAllSides() {
  distFront = getCalibratedDistance(TRIG_FRONT, ECHO_FRONT, OFFSET_FRONT);
  distLeft  = getCalibratedDistance(TRIG_LEFT,  ECHO_LEFT,  OFFSET_LEFT);
  distRight = getCalibratedDistance(TRIG_RIGHT, ECHO_RIGHT, OFFSET_RIGHT);
  distBack  = getCalibratedDistance(TRIG_BACK,  ECHO_BACK,  OFFSET_BACK);

  Serial.printf("SCAN -> F:%ldcm | L:%ldcm | R:%ldcm | B:%ldcm\n", distFront, distLeft, distRight, distBack);
}

// --- Scan All 4 Sides & Move to the Most Free Side ---
void moveToFreestSide() {
  long maxDist = distFront;
  String bestDir = "FRONT";

  if (distLeft  > maxDist) { maxDist = distLeft;  bestDir = "LEFT"; }
  if (distRight > maxDist) { maxDist = distRight; bestDir = "RIGHT"; }
  if (distBack  > maxDist) { maxDist = distBack;  bestDir = "BACK"; }

  Serial.println("Freest side: " + bestDir + " (" + String(maxDist) + "cm)");

  // Back up slightly if front is blocked so square corners clear cleanly
  if (distFront <= FRONT_BACK_DIST && distBack > SIDE_DIST) {
    moveBackward();
    delay(BACKUP_MS);
    stopRobot();
    delay(150);
  }

  if (maxDist <= FRONT_BACK_DIST) {
    // Tight corner / boxed in -> spin ~180° to escape
    turnRight();
    delay(TURN_180_MS);
    stopRobot();
  } else if (bestDir == "LEFT" && distLeft > SIDE_DIST) {
    turnLeft();
    delay(TURN_90_MS);
    stopRobot();
    delay(100);
    moveForward();
    delay(300);
  } else if (bestDir == "RIGHT" && distRight > SIDE_DIST) {
    turnRight();
    delay(TURN_90_MS);
    stopRobot();
    delay(100);
    moveForward();
    delay(300);
  } else if (bestDir == "BACK" && distBack > FRONT_BACK_DIST) {
    moveBackward();
    delay(BACKUP_MS);
    stopRobot();
    delay(150);
    turnRight();
    delay(TURN_180_MS);
    stopRobot();
  } else {
    moveForward();
    delay(300);
  }
}

void checkModeButton() {
  bool currentState = digitalRead(MODE_BUTTON);
  if (currentState == LOW && lastButtonState == HIGH && (millis() - lastDebounceTime > debounceDelay)) {
    lastDebounceTime = millis();
    if (robotMode == "MANUAL") {
      startAutoMode();
    } else {
      startManualMode();
    }
  }
  lastButtonState = currentState;
}

void setup() {
  Serial.begin(115200);

  Wire.begin(LCD_SDA, LCD_SCL);
  lcd.init();
  lcd.backlight();
  lcd.setCursor(0, 0);
  lcd.print("FloorCleanBot   ");
  lcd.setCursor(0, 1);
  lcd.print("IP: 192.168.4.1 ");
  delay(2000);
  lcd.clear();

  pinMode(IN1, OUTPUT); pinMode(IN2, OUTPUT);
  pinMode(IN3, OUTPUT); pinMode(IN4, OUTPUT);
  stopRobot();

  pinMode(RELAY_VACUUM, OUTPUT);
  pinMode(RELAY_PUMP, OUTPUT);
  digitalWrite(RELAY_VACUUM, LOW); // Active HIGH: start OFF
  digitalWrite(RELAY_PUMP, LOW);   // Active HIGH: start OFF

  pinMode(MODE_BUTTON, INPUT_PULLUP);

  pinMode(TRIG_FRONT, OUTPUT); pinMode(ECHO_FRONT, INPUT);
  pinMode(TRIG_LEFT, OUTPUT);  pinMode(ECHO_LEFT, INPUT);
  pinMode(TRIG_RIGHT, OUTPUT); pinMode(ECHO_RIGHT, INPUT);
  pinMode(TRIG_BACK, OUTPUT);  pinMode(ECHO_BACK, INPUT);

  WiFi.mode(WIFI_AP);
  WiFi.softAPConfig(local_ip, gateway, subnet);
  WiFi.softAP(ap_ssid, ap_pass);

  dnsServer.start(DNS_PORT, "*", local_ip);

  server.on("/", handleRoot);
  server.on("/STATUS", []() {
    String info = robotMode + "|F:" + String(distFront) + "cm L:" + String(distLeft) +
                  "cm R:" + String(distRight) + "cm B:" + String(distBack) + "cm";
    server.send(200, "text/plain", info);
  });
  server.on("/F", []() { robotMode = "MANUAL"; moveForward();  lastLcdUpdate = 0; server.send(200, "text/plain", "OK"); });
  server.on("/B", []() { robotMode = "MANUAL"; moveBackward(); lastLcdUpdate = 0; server.send(200, "text/plain", "OK"); });
  server.on("/L", []() { robotMode = "MANUAL"; turnLeft();     lastLcdUpdate = 0; server.send(200, "text/plain", "OK"); });
  server.on("/R", []() { robotMode = "MANUAL"; turnRight();    lastLcdUpdate = 0; server.send(200, "text/plain", "OK"); });
  server.on("/S", []() { robotMode = "MANUAL"; stopRobot();    lastLcdUpdate = 0; server.send(200, "text/plain", "OK"); });

  server.on("/AUTO",   []() { startAutoMode();   server.send(200, "text/plain", "OK"); });
  server.on("/MANUAL", []() { startManualMode(); server.send(200, "text/plain", "OK"); });

  server.on("/VAC", []() {
    vacuumOn = !vacuumOn;
    digitalWrite(RELAY_VACUUM, vacuumOn ? HIGH : LOW);
    lastLcdUpdate = 0;
    server.send(200, "text/plain", "OK");
  });
  server.on("/PUMP", []() {
    pumpOn = !pumpOn;
    digitalWrite(RELAY_PUMP, pumpOn ? HIGH : LOW);
    lastLcdUpdate = 0;
    server.send(200, "text/plain", "OK");
  });

  server.on("/generate_204", handleCaptivePortal);
  server.on("/gen_204", handleCaptivePortal);
  server.on("/hotspot-detect.html", handleCaptivePortal);
  server.on("/connecttest.txt", handleCaptivePortal);
  server.on("/fwlink", handleCaptivePortal);
  server.onNotFound(handleCaptivePortal);

  server.begin();

  // Start in AUTO mode with initial 2.5s relay pulse
  autoRelayState = true;
  lastRelayToggleTime = millis();
  setRelays(true);

  Serial.println("Captive Portal Ready -> http://192.168.4.1 (AUTO Mode)");
}

void loop() {
  dnsServer.processNextRequest();
  server.handleClient();
  checkWiFiConnectionChange();
  checkModeButton();
  updateLCD();

  if (robotMode == "AUTO") {
    handleAutoRelays();
    scanAllSides();
    updateLCD();

    // If any sensor detects an obstacle within high-range thresholds
    if (distFront <= FRONT_BACK_DIST || distBack <= FRONT_BACK_DIST ||
        distLeft  <= SIDE_DIST       || distRight <= SIDE_DIST) {

      stopRobot();
      delay(200);
      Serial.println("Obstacle detected! Scanning all sides for freest path...");
      scanAllSides();
      updateLCD();
      moveToFreestSide();
    } else {
      moveForward();
    }
  }
}