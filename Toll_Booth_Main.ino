#include <SPI.h>
#include <MFRC522.h>
#include <ESP32Servo.h>
#include <WiFi.h>
#include <WebServer.h>
#include <Preferences.h>

// ==========================================
// 1. HARDWARE PINOUT
// ==========================================
#define SS_PIN        5   // RC522 SDA
#define RST_PIN       22  // RC522 RST
#define SERVO_PIN     14  // SG90/MG90S Servo Signal
#define GREEN_LED     25  // Green LED (+)
#define RED_LED       26  // Red LED (+)
#define BUZZER_PIN    33  // Active-LOW Buzzer I/O (LOW = ON, HIGH = OFF)
#define IR_SENSOR_PIN 27  // IR Obstacle Sensor OUT (LOW = Car Detected)

// ==========================================
// 2. TOLL RATES & TIMING RULES
// ==========================================
const int CAR_TOLL        = 65;     // ₹65 for Car
const int TRUCK_TOLL      = 150;    // ₹150 for Truck
const unsigned long COOLDOWN_MS    = 60000; // 60-second anti-passback lock
const unsigned long CLEAR_DELAY_MS = 1000;  // Close gate 1.0 sec after IR clears
const unsigned long MAX_WAIT_MS    = 15000; // Safety timeout if car never arrives

// ==========================================
// 3. VEHICLE DATABASE (UPDATE YOUR NEW CARD UIDs HERE)
// ==========================================
struct Vehicle {
  String uid;
  String regNo;
  String type;       // "Car" or "Truck"
  int defaultBal;
  int balance;
  unsigned long lastUsedMs;
  bool everUsed;
};

// Replace the placeholder UIDs below with your new cards' UIDs from Serial Monitor!
const int NUM_VEHICLES = 2;
Vehicle vehicles[NUM_VEHICLES] = {
  {"69 F4 85 E6", "TN 38 AB 1001", "Car",   100, 100, 0, false}, // Card 1 (Car: ₹65 toll)
  {"69 D0 EF 39", "TN 38 CD 2045", "Truck", 200, 200, 0, false}  // Card 2 (Truck: ₹150 toll)
};

// ==========================================
// 4. SYSTEM STATE MACHINE & GLOBALS
// ==========================================
enum SystemState {
  STATE_BOOT,
  STATE_IDLE,
  STATE_ACCESS_GRANTED,
  STATE_ACCESS_DENIED,
  STATE_TAILGATE_ALARM,
  STATE_FAILSAFE
};

SystemState currentState = STATE_BOOT;
MFRC522 mfrc522(SS_PIN, RST_PIN);
Servo gateServo;
WebServer server(80);
Preferences prefs;

// Telemetry & Logs
String lastDecision = "SYSTEM BOOTING";
String lastUid      = "—";
String lastVehicle  = "Waiting for Tag...";
String lastType     = "—";
int lastFare        = 0;
int lastBalance     = 0;
long totalRevenue   = 0;
int vehiclesPassed  = 0;
int eventSeq        = 0;

// Gate & IR Tracking
bool carSeenUnderGate = false;
unsigned long gateOpenedAtMs = 0;
unsigned long irClearedAtMs  = 0;
unsigned long denyStartedMs  = 0;
unsigned long gateClosedAtMs = 0;
unsigned long beamBrokenStart = 0;
unsigned long lastBlinkMs    = 0;
bool blinkState              = false;
int spiFailStrikes           = 0;

// ==========================================
// 5. PERSISTENT FLASH STORAGE (SURVIVES UNPLUGGING)
// ==========================================
void loadFromFlash() {
  prefs.begin("autominds", false);
  totalRevenue   = prefs.getLong("rev", 0);
  vehiclesPassed = prefs.getInt("cnt", 0);
  for (int i = 0; i < NUM_VEHICLES; i++) {
    String key = "bal_" + String(i);
    vehicles[i].balance = prefs.getInt(key.c_str(), vehicles[i].defaultBal);
  }
}

void saveVehicleBalance(int idx) {
  String key = "bal_" + String(idx);
  prefs.putInt(key.c_str(), vehicles[idx].balance);
  prefs.putLong("rev", totalRevenue);
  prefs.putInt("cnt", vehiclesPassed);
}

void resetAllFlash() {
  totalRevenue = 0;
  vehiclesPassed = 0;
  prefs.putLong("rev", 0);
  prefs.putInt("cnt", 0);
  for (int i = 0; i < NUM_VEHICLES; i++) {
    vehicles[i].balance = vehicles[i].defaultBal;
    vehicles[i].everUsed = false;
    vehicles[i].lastUsedMs = 0;
    String key = "bal_" + String(i);
    prefs.putInt(key.c_str(), vehicles[i].defaultBal);
  }
}

// ==========================================
// 6. SMOOTH SERVO & AUDIO/VISUAL HELPERS
// ==========================================
void moveGateSmooth(int targetAngle) {
  int current = gateServo.read();
  if (current < 0 || current > 180) current = 0;
  if (targetAngle > current) {
    for (int pos = current; pos <= targetAngle; pos += 10) {
      gateServo.write(pos);
      delay(20);
    }
  } else {
    for (int pos = current; pos >= targetAngle; pos -= 10) {
      gateServo.write(pos);
      delay(20);
    }
  }
  gateServo.write(targetAngle);
}

void beep(int count, int onMs, int offMs) {
  for (int i = 0; i < count; i++) {
    digitalWrite(BUZZER_PIN, LOW);
    delay(onMs);
    digitalWrite(BUZZER_PIN, HIGH);
    if (i < count - 1) delay(offMs);
  }
}

bool isCarAtGate() {
  // Standard IR obstacle modules output LOW when an object blocks the beam
  return digitalRead(IR_SENSOR_PIN) == LOW;
}

String getStateName() {
  switch (currentState) {
    case STATE_BOOT:           return "BOOT";
    case STATE_IDLE:           return "IDLE / READY";
    case STATE_ACCESS_GRANTED: return "ACCESS_GRANTED";
    case STATE_ACCESS_DENIED:  return "ACCESS_DENIED";
    case STATE_TAILGATE_ALARM: return "TAILGATE_ALARM";
    case STATE_FAILSAFE:       return "FAILSAFE";
  }
  return "UNKNOWN";
}

// ==========================================
// 7. WEB DASHBOARD & API ENDPOINTS
// ==========================================
void handleRoot() {
  String html = R"rawliteral(
<!DOCTYPE html>
<html lang="en">
<head>
  <meta charset="UTF-8">
  <meta name="viewport" content="width=device-width, initial-scale=1.0">
  <title>AutoMinds Toll Booth — Live Console</title>
  <style>
    :root {
      --bg: #070b14;
      --card: rgba(17, 25, 40, 0.88);
      --border: rgba(56, 189, 248, 0.24);
      --accent: #38bdf8;
      --green: #10b981;
      --red: #ef4444;
      --amber: #f59e0b;
      --text: #f1f5f9;
      --muted: #94a3b8;
    }
    * { box-sizing: border-box; margin: 0; padding: 0; }
    body {
      font-family: 'Segoe UI', system-ui, -apple-system, sans-serif;
      background: radial-gradient(circle at top, #0f172a 0%, #050811 100%);
      color: var(--text);
      min-height: 100vh;
      padding: 20px 16px;
      display: flex;
      flex-direction: column;
      align-items: center;
    }
    .container { width: 100%; max-width: 1040px; }
    .header {
      text-align: center;
      margin-bottom: 20px;
      padding-bottom: 14px;
      border-bottom: 1px solid var(--border);
    }
    .badge {
      display: inline-block;
      background: rgba(56, 189, 248, 0.12);
      border: 1px solid var(--accent);
      color: var(--accent);
      font-size: 0.75rem;
      font-weight: 700;
      letter-spacing: 1.5px;
      padding: 4px 12px;
      border-radius: 999px;
      margin-bottom: 8px;
    }
    h1 {
      font-size: clamp(1.6rem, 3.5vw, 2.25rem);
      font-weight: 800;
      background: linear-gradient(90deg, #ffffff, #38bdf8);
      -webkit-background-clip: text;
      -webkit-text-fill-color: transparent;
    }
    .subtitle { color: var(--muted); font-size: 0.9rem; margin-top: 4px; }

    .gate-banner {
      background: var(--card);
      border: 1px solid var(--border);
      border-radius: 16px;
      padding: 18px 24px;
      margin-bottom: 18px;
      display: flex;
      align-items: center;
      justify-content: space-between;
      gap: 20px;
      box-shadow: 0 10px 30px rgba(0, 0, 0, 0.45);
    }
    .decision-pill {
      margin-top: 6px;
      font-size: 1.4rem;
      font-weight: 800;
      color: var(--accent);
    }
    .ir-badge {
      display: inline-block;
      margin-top: 8px;
      padding: 4px 10px;
      border-radius: 6px;
      font-size: 0.8rem;
      font-weight: 700;
      background: rgba(148, 163, 184, 0.15);
      color: var(--muted);
    }
    .ir-badge.blocked { background: rgba(245, 158, 11, 0.2); color: var(--amber); border: 1px solid var(--amber); }

    .gate-visual { position: relative; width: 150px; height: 85px; flex-shrink: 0; }
    .post {
      position: absolute; bottom: 8px; left: 16px; width: 18px; height: 46px;
      background: linear-gradient(180deg, #64748b, #334155);
      border-radius: 4px 4px 0 0; border: 1px solid #94a3b8;
    }
    .arm {
      position: absolute; bottom: 42px; left: 24px; width: 112px; height: 10px;
      background: repeating-linear-gradient(45deg, #ef4444, #ef4444 10px, #ffffff 10px, #ffffff 20px);
      border-radius: 5px; transform-origin: 4px 50%; transform: rotate(0deg);
      transition: transform 0.35s cubic-bezier(0.22, 1, 0.36, 1);
    }
    .arm.open { transform: rotate(-82deg); }
    .road { position: absolute; bottom: 4px; left: 6px; right: 6px; height: 4px; background: #334155; }

    .grid {
      display: grid;
      grid-template-columns: repeat(auto-fit, minmax(220px, 1fr));
      gap: 14px;
      margin-bottom: 18px;
    }
    .card {
      background: var(--card);
      border: 1px solid var(--border);
      border-radius: 14px;
      padding: 16px 18px;
    }
    .label { font-size: 0.74rem; text-transform: uppercase; letter-spacing: 1px; color: var(--muted); font-weight: 700; }
    .value { font-size: 1.3rem; font-weight: 800; margin-top: 6px; }
    .sub-value { font-size: 0.82rem; color: var(--muted); margin-top: 4px; }

    .state-granted { border-color: var(--green) !important; box-shadow: 0 0 22px rgba(16, 185, 129, 0.25); }
    .state-denied  { border-color: var(--red) !important;   box-shadow: 0 0 22px rgba(239, 68, 68, 0.28); }

    .panel-row {
      display: grid;
      grid-template-columns: 1.4fr 1fr;
      gap: 16px;
      margin-bottom: 18px;
    }
    @media (max-width: 780px) { .panel-row { grid-template-columns: 1fr; } }

    .log-list { list-style: none; font-size: 0.88rem; margin-top: 10px; max-height: 240px; overflow-y: auto; }
    .log-list li {
      padding: 8px 11px; border-radius: 8px; background: rgba(15, 23, 42, 0.7);
      margin-bottom: 6px; display: flex; justify-content: space-between; gap: 10px;
      border-left: 3px solid var(--accent);
    }
    .log-list li.granted { border-left-color: var(--green); }
    .log-list li.denied  { border-left-color: var(--red); }

    table { width: 100%; border-collapse: collapse; margin-top: 10px; font-size: 0.88rem; }
    th, td { text-align: left; padding: 8px 6px; border-bottom: 1px solid rgba(148,163,184,0.15); }
    th { color: var(--muted); font-size: 0.75rem; text-transform: uppercase; }

    .btn {
      background: linear-gradient(135deg, #0284c7, #2563eb);
      color: #fff; border: none; padding: 11px 20px; font-size: 0.9rem;
      font-weight: 700; border-radius: 9px; cursor: pointer;
    }
    .btn-sm {
      background: rgba(16, 185, 129, 0.2); border: 1px solid var(--green);
      color: #6ee7b7; padding: 4px 9px; border-radius: 6px; cursor: pointer; font-weight: 700; font-size: 0.78rem;
    }
    .btn-sm:hover { background: rgba(16, 185, 129, 0.35); }
  </style>
</head>
<body>
  <div class="container">
    <div class="header">
      <div class="badge">TEAM AUTO MINDS &bull; ASTERIX EXPO 2026</div>
      <h1>AutoMinds Toll Booth</h1>
      <div class="subtitle">Automated FASTag Lane &bull; Persistent NVS Ledger &bull; Anti-Tailgating Control</div>
    </div>

    <div class="gate-banner" id="bannerCard">
      <div>
        <div class="label">LANE 01 &mdash; LIVE CONTROLLER DECISION</div>
        <div class="decision-pill" id="decisionText">READY FOR VEHICLE</div>
        <div class="sub-value" id="stateSub">State: IDLE / READY</div>
        <div class="ir-badge" id="irBadge">IR LANE SENSOR: CLEAR</div>
      </div>
      <div class="gate-visual">
        <div class="arm" id="gateArm"></div>
        <div class="post"></div>
        <div class="road"></div>
      </div>
    </div>

    <div class="grid">
      <div class="card">
        <div class="label">Last Scanned Vehicle</div>
        <div class="value" id="vehicleText">Waiting for Tag...</div>
        <div class="sub-value" id="uidText">UID: &mdash; | Type: &mdash;</div>
      </div>
      <div class="card">
        <div class="label">Last Toll &amp; Wallet Balance</div>
        <div class="value" id="balText">&#8377;0</div>
        <div class="sub-value" id="fareText">Car: &#8377;65 &bull; Truck: &#8377;150</div>
      </div>
      <div class="card">
        <div class="label">Total Revenue &amp; Traffic</div>
        <div class="value" style="color:#10b981;" id="revenueText">&#8377;0</div>
        <div class="sub-value" id="countText">Vehicles Passed: 0</div>
      </div>
    </div>

    <div class="panel-row">
      <div class="card">
        <div class="label">Transaction &amp; Security Audit Log</div>
        <ul class="log-list" id="activityLog">
          <li><span>System online &mdash; NVS flash balances loaded</span><span style="color:#94a3b8;">BOOT</span></li>
        </ul>
      </div>

      <div class="card">
        <div class="label">Registered Fleet Wallets (Quick Recharge)</div>
        <table>
          <thead>
            <tr><th>Reg No.</th><th>Type</th><th>Bal</th><th>Action</th></tr>
          </thead>
          <tbody id="fleetBody"></tbody>
        </table>
      </div>
    </div>

    <div style="text-align:center;">
      <button class="btn" onclick="rechargeAll()">&#8635; Reset All Wallets &amp; Counters (Full Demo Reset)</button>
    </div>
  </div>

  <script>
    let lastSeq = -1;

    function addLog(msg, type) {
      const list = document.getElementById('activityLog');
      const li = document.createElement('li');
      if (type) li.className = type;
      const now = new Date().toLocaleTimeString([], { hour: '2-digit', minute: '2-digit', second: '2-digit' });
      li.innerHTML = `<span>${msg}</span><span style="color:#94a3b8;white-space:nowrap;">${now}</span>`;
      list.insertBefore(li, list.firstChild);
      if (list.children.length > 15) list.removeChild(list.lastChild);
    }

    async function updateDashboard() {
      try {
        const res = await fetch('/status');
        const d = await res.json();

        document.getElementById('stateSub').innerText = 'State: ' + d.state;
        document.getElementById('decisionText').innerText = d.decision;
        document.getElementById('vehicleText').innerText = d.vehicle;
        document.getElementById('uidText').innerText = `UID: ${d.uid} | Type: ${d.type}`;
        document.getElementById('balText').innerHTML = `&#8377;${d.balance}`;
        document.getElementById('fareText').innerHTML = d.fare > 0 ? `Deducted: &#8377;${d.fare} (Car &#8377;65 / Truck &#8377;150)` : 'Car: &#8377;65 &bull; Truck: &#8377;150';
        document.getElementById('revenueText').innerHTML = `&#8377;${d.revenue}`;
        document.getElementById('countText').innerText = `Vehicles Passed: ${d.count}`;

        const irEl = document.getElementById('irBadge');
        if (d.irBlocked) {
          irEl.innerText = 'IR LANE SENSOR: VEHICLE AT GATE';
          irEl.classList.add('blocked');
        } else {
          irEl.innerText = 'IR LANE SENSOR: CLEAR';
          irEl.classList.remove('blocked');
        }

        const arm = document.getElementById('gateArm');
        const banner = document.getElementById('bannerCard');
        const decEl = document.getElementById('decisionText');
        banner.classList.remove('state-granted', 'state-denied');

        if (d.state === 'ACCESS_GRANTED') {
          arm.classList.add('open');
          banner.classList.add('state-granted');
          decEl.style.color = '#10b981';
        } else if (d.state === 'ACCESS_DENIED' || d.state === 'TAILGATE_ALARM' || d.state === 'FAILSAFE') {
          arm.classList.remove('open');
          banner.classList.add('state-denied');
          decEl.style.color = '#ef4444';
        } else {
          arm.classList.remove('open');
          decEl.style.color = '#38bdf8';
        }

        // Update fleet table
        let rows = '';
        d.fleet.forEach((v, idx) => {
          rows += `<tr>
            <td><strong>${v.reg}</strong></td>
            <td>${v.type}</td>
            <td>&#8377;${v.bal}</td>
            <td><button class="btn-sm" onclick="topUp(${idx})">+&#8377;200</button></td>
          </tr>`;
        });
        document.getElementById('fleetBody').innerHTML = rows;

        if (d.seq !== lastSeq && d.seq > 0) {
          lastSeq = d.seq;
          const logType = d.state === 'ACCESS_GRANTED' ? 'granted' : 'denied';
          addLog(`${d.decision} &mdash; ${d.vehicle} (${d.uid})`, logType);
        }
      } catch (e) {}
    }

    async function topUp(idx) {
      await fetch('/topup?i=' + idx);
      addLog(`Recharged +&#8377;200 to vehicle #${idx + 1}`, 'granted');
      updateDashboard();
    }

    async function rechargeAll() {
      await fetch('/recharge');
      addLog('Full demo reset: all wallets restored to defaults', 'granted');
      updateDashboard();
    }

    setInterval(updateDashboard, 350);
    updateDashboard();
  </script>
</body>
</html>
)rawliteral";
  server.send(200, "text/html; charset=utf-8", html);
}

void handleStatus() {
  String json = "{";
  json += "\"state\":\"" + getStateName() + "\",";
  json += "\"decision\":\"" + lastDecision + "\",";
  json += "\"uid\":\"" + lastUid + "\",";
  json += "\"vehicle\":\"" + lastVehicle + "\",";
  json += "\"type\":\"" + lastType + "\",";
  json += "\"fare\":" + String(lastFare) + ",";
  json += "\"balance\":" + String(lastBalance) + ",";
  json += "\"revenue\":" + String(totalRevenue) + ",";
  json += "\"count\":" + String(vehiclesPassed) + ",";
  json += "\"irBlocked\":" + String(isCarAtGate() ? "true" : "false") + ",";
  json += "\"seq\":" + String(eventSeq) + ",";
  json += "\"fleet\":[";
  for (int i = 0; i < NUM_VEHICLES; i++) {
    if (i > 0) json += ",";
    json += "{\"reg\":\"" + vehicles[i].regNo + "\",\"type\":\"" + vehicles[i].type + "\",\"bal\":" + String(vehicles[i].balance) + "}";
  }
  json += "]}";
  server.send(200, "application/json", json);
}

void handleTopUp() {
  if (server.hasArg("i")) {
    int idx = server.arg("i").toInt();
    if (idx >= 0 && idx < NUM_VEHICLES) {
      vehicles[idx].balance += 200;
      vehicles[idx].everUsed = false; // Clear cooldown on recharge so judges can re-test immediately
      saveVehicleBalance(idx);
      lastDecision = "RECHARGED +Rs.200 (" + vehicles[idx].regNo + ")";
      lastVehicle  = vehicles[idx].regNo;
      lastType     = vehicles[idx].type;
      lastBalance  = vehicles[idx].balance;
      lastFare     = 0;
      eventSeq++;
      Serial.println("[RECHARGE] " + vehicles[idx].regNo + " New Bal: Rs." + String(vehicles[idx].balance));
    }
  }
  server.send(200, "text/plain", "OK");
}

void handleRecharge() {
  resetAllFlash();
  lastDecision = "ALL WALLETS RESET";
  lastUid      = "—";
  lastVehicle  = "Waiting for Tag...";
  lastType     = "—";
  lastFare     = 0;
  lastBalance  = 0;
  eventSeq++;
  Serial.println("[RESET] All balances restored and saved to flash.");
  server.send(200, "text/plain", "OK");
}

// ==========================================
// 8. SETUP
// ==========================================
void setup() {
  Serial.begin(115200);
  pinMode(GREEN_LED, OUTPUT);
  pinMode(RED_LED, OUTPUT);
  pinMode(BUZZER_PIN, OUTPUT);
  pinMode(IR_SENSOR_PIN, INPUT);

  digitalWrite(GREEN_LED, LOW);
  digitalWrite(RED_LED, LOW);
  digitalWrite(BUZZER_PIN, HIGH); // Buzzer OFF

  gateServo.attach(SERVO_PIN, 500, 2400);
  gateServo.write(0);

  loadFromFlash();

  SPI.begin();
  mfrc522.PCD_Init();

  WiFi.softAP("AutoMinds_Toll", "12345678");
  Serial.println("\n[WIFI] Connect to 'AutoMinds_Toll' (Pass: 12345678)");
  Serial.println("[WEB]  Open http://" + WiFi.softAPIP().toString());

  server.on("/", handleRoot);
  server.on("/status", handleStatus);
  server.on("/topup", handleTopUp);
  server.on("/recharge", handleRecharge);
  server.begin();

  byte v = mfrc522.PCD_ReadRegister(mfrc522.VersionReg);
  if (v == 0x00 || v == 0xFF) {
    currentState = STATE_FAILSAFE;
    lastDecision = "FAILSAFE: RC522 DISCONNECTED";
  } else {
    digitalWrite(GREEN_LED, HIGH);
    delay(200);
    digitalWrite(GREEN_LED, LOW);
    currentState = STATE_IDLE;
    lastDecision = "READY FOR VEHICLE";
    Serial.println("[BOOT] System Ready. Tap any RFID card to see its UID!");
  }
}

// ==========================================
// 9. MAIN STATE MACHINE LOOP
// ==========================================
void loop() {
  server.handleClient();
  unsigned long now = millis();

  // Watchdog: check RC522 health every 500ms while idle
  static unsigned long lastHealthCheck = 0;
  if (now - lastHealthCheck >= 500) {
    lastHealthCheck = now;
    byte v = mfrc522.PCD_ReadRegister(mfrc522.VersionReg);
    if (v == 0x00 || v == 0xFF) {
      spiFailStrikes++;
      if (spiFailStrikes >= 3 && currentState != STATE_FAILSAFE) {
        currentState = STATE_FAILSAFE;
        lastDecision = "FAILSAFE: SENSOR DISCONNECTED";
        moveGateSmooth(0);
        digitalWrite(GREEN_LED, LOW);
      }
    } else {
      spiFailStrikes = 0;
      if (currentState == STATE_FAILSAFE) {
        mfrc522.PCD_Init();
        currentState = STATE_IDLE;
        lastDecision = "READY FOR VEHICLE";
        digitalWrite(RED_LED, LOW);
        digitalWrite(BUZZER_PIN, HIGH);
      }
    }
  }

  switch (currentState) {
    case STATE_FAILSAFE:
      if (now - lastBlinkMs >= 300) {
        lastBlinkMs = now;
        blinkState = !blinkState;
        digitalWrite(RED_LED, blinkState);
        digitalWrite(BUZZER_PIN, blinkState ? LOW : HIGH);
      }
      break;

    case STATE_IDLE:
      // 1. ANTI-TAILGATING CHECK: Car enters IR beam without a valid scan!
      if (isCarAtGate() && (now - gateClosedAtMs > 800)){
        currentState  = STATE_TAILGATE_ALARM;
        lastDecision  = "TAILGATE ALERT! NO VALID TAG";
        lastUid       = "NONE";
        lastVehicle   = "Unscanned Vehicle";
        lastType      = "Intrusion";
        lastFare      = 0;
        denyStartedMs = now;
        eventSeq++;
        Serial.println("[ALERT] Tailgating / Unscanned vehicle detected at gate!");
        digitalWrite(RED_LED, HIGH);
        beep(4, 120, 80);
        break;
      }

      // 2. CHECK FOR RFID CARD TAP
      if (!mfrc522.PICC_IsNewCardPresent() || !mfrc522.PICC_ReadCardSerial()) {
        break;
      }

      {
        String scannedUid = "";
        for (byte i = 0; i < mfrc522.uid.size; i++) {
          if (mfrc522.uid.uidByte[i] < 0x10) scannedUid += "0";
          scannedUid += String(mfrc522.uid.uidByte[i], HEX);
          if (i < mfrc522.uid.size - 1) scannedUid += " ";
        }
        scannedUid.toUpperCase();
        mfrc522.PICC_HaltA();
        mfrc522.PCD_StopCrypto1();

        lastUid = scannedUid;
        int foundIdx = -1;
        for (int i = 0; i < NUM_VEHICLES; i++) {
          if (vehicles[i].uid == scannedUid) {
            foundIdx = i;
            break;
          }
        }

        // Case A: Unknown / Unregistered Tag
        if (foundIdx == -1) {
          currentState  = STATE_ACCESS_DENIED;
          lastDecision  = "DENIED: UNREGISTERED TAG";
          lastVehicle   = "Unknown Vehicle";
          lastType      = "Unregistered";
          lastFare      = 0;
          lastBalance   = 0;
          denyStartedMs = now;
          eventSeq++;
          Serial.println("[DENIED] Unknown Tag UID: " + scannedUid);
          digitalWrite(RED_LED, HIGH);
          beep(3, 120, 100);
          break;
        }

        Vehicle &v = vehicles[foundIdx];
        int tollCost = (v.type == "Truck") ? TRUCK_TOLL : CAR_TOLL;
        lastVehicle  = v.regNo;
        lastType     = v.type;
        lastBalance  = v.balance;

        // Case B: Card Reused Within 60 Seconds (Anti-Passback)
        if (v.everUsed && (now - v.lastUsedMs < COOLDOWN_MS)) {
          unsigned long secsLeft = (COOLDOWN_MS - (now - v.lastUsedMs)) / 1000;
          currentState  = STATE_ACCESS_DENIED;
          lastDecision  = "DENIED: CARD REUSED (" + String(secsLeft) + "s LEFT)";
          lastFare      = 0;
          denyStartedMs = now;
          eventSeq++;
          Serial.println("[DENIED] Reused card too soon: " + v.regNo);
          digitalWrite(RED_LED, HIGH);
          beep(3, 120, 100);
          break;
        }

        // Case C: Low Balance
        if (v.balance < tollCost) {
          currentState  = STATE_ACCESS_DENIED;
          lastDecision  = "DENIED: LOW BALANCE (Need Rs." + String(tollCost) + ")";
          lastFare      = 0;
          denyStartedMs = now;
          eventSeq++;
          Serial.println("[DENIED] Low Balance for " + v.regNo + " | Bal: Rs." + String(v.balance));
          digitalWrite(RED_LED, HIGH);
          beep(3, 120, 100);
          break;
        }

        // Case D: Valid Pass -> Deduct Toll, Save to Flash, Lift Gate Immediately (< 1s)
        v.balance   -= tollCost;
        v.lastUsedMs = now;
        v.everUsed   = true;
        totalRevenue += tollCost;
        vehiclesPassed++;
        saveVehicleBalance(foundIdx);

        lastFare     = tollCost;
        lastBalance  = v.balance;
        lastDecision = "GRANTED: " + v.regNo + " (-Rs." + String(tollCost) + ")";
        currentState = STATE_ACCESS_GRANTED;
        eventSeq++;

        Serial.println("[GRANTED] " + v.regNo + " (" + v.type + ") | Toll: Rs." + String(tollCost) + " | New Bal: Rs." + String(v.balance));
        digitalWrite(GREEN_LED, HIGH);
        beep(1, 150, 0);
        moveGateSmooth(90); // Lifts well under 1 second!

        gateOpenedAtMs   = millis();
        carSeenUnderGate = isCarAtGate();
        irClearedAtMs    = 0;
        beamBrokenStart = 0;
      }
      break;

    case STATE_ACCESS_GRANTED:
      {
        // Wait 1.2s for servo motor to finish lifting without electrical noise
        if (now - gateOpenedAtMs < 1200) {
          break;
        }

        bool blockedNow = isCarAtGate();
        static unsigned long beamBrokenStart = 0;
        static unsigned long beamClearStart  = 0;

        if (blockedNow) {
          beamClearStart = 0;
          if (beamBrokenStart == 0) beamBrokenStart = now;
          // Car must solidly block the IR beam for 60ms to register entry
          if (now - beamBrokenStart >= 60) {
            if (!carSeenUnderGate) {
              Serial.println("[IR] Vehicle detected under gate -> holding open...");
            }
            carSeenUnderGate = true;
            irClearedAtMs    = 0;
          }
        } else {
          beamBrokenStart = 0;
          if (carSeenUnderGate) {
            if (beamClearStart == 0) beamClearStart = now;
            // Beam must stay solidly clear for 60ms (prevents 1ms flicker from closing gate)
            if (now - beamClearStart >= 60) {
              if (irClearedAtMs == 0) {
                irClearedAtMs = now;
                Serial.println("[IR] Vehicle cleared beam -> closing in 1.0s...");
              } else if (now - irClearedAtMs >= CLEAR_DELAY_MS) {
                moveGateSmooth(0);
                gateClosedAtMs   = millis();
                carSeenUnderGate = false;
                beamClearStart   = 0;
                digitalWrite(GREEN_LED, LOW);
                currentState = STATE_IDLE;
                lastDecision = "READY FOR VEHICLE";
                Serial.println("[GATE] Gate Closed.");
              }
            }
          } else if (now - gateOpenedAtMs >= MAX_WAIT_MS) {
            // Safety close after 15s if card was tapped by hand and no car drove through
            moveGateSmooth(0);
            gateClosedAtMs   = millis();
            beamClearStart   = 0;
            digitalWrite(GREEN_LED, LOW);
            currentState = STATE_IDLE;
            lastDecision = "READY FOR VEHICLE";
            Serial.println("[GATE] 15s Timeout (no car passed) -> Gate Closed.");
          }
        }
      }
      break;

    case STATE_ACCESS_DENIED:
      if (now - denyStartedMs >= 2500) {
        digitalWrite(RED_LED, LOW);
        currentState = STATE_IDLE;
        lastDecision = "READY FOR VEHICLE";
      }
      break;

    case STATE_TAILGATE_ALARM:
      // Keep alarm active while vehicle blocks gate + 1.5s after it backs away
      if (isCarAtGate()) {
        denyStartedMs = now;
      } else if (now - denyStartedMs >= 1500) {
        digitalWrite(RED_LED, LOW);
        currentState = STATE_IDLE;
        lastDecision = "READY FOR VEHICLE";
      }
      break;
  }
}
