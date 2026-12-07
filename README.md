# Automated RFID Toll Booth System

**Team Auto Minds | Team 2 | Asterix Expo 2026**

An embedded hardware and software toll collection prototype built on the ESP32 DevKit V1. The system uses a non-blocking 6-state Finite State Machine (FSM) to handle vehicle authentication, dynamic tariff deduction, anti-tailgating security and real-time web telemetry without external cloud dependencies.

## Key Features

* **6-State Finite State Machine (FSM):** Deterministic non-blocking transitions across `BOOT / SELF-TEST`, `IDLE / READY`, `ACCESS_GRANTED`, `ACCESS_DENIED`, `TAILGATE_ALARM` and `FAILSAFE` states.
* **Dynamic Vehicle Tariffs:** Differentiates registered vehicle classes via RC522 RFID UIDs, deducting **₹65** for Cars and **₹150** for Trucks while blocking unregistered or low-balance tags.
* **Anti-Tailgating & Safe Gate Clearance:** Uses an active-LOW IR obstacle sensor (`G27`) to detect unscanned vehicles attempting to slip through and holds the barrier open until 1.0 second after the vehicle clears.
* **Non-Volatile Storage (NVS):** Persists vehicle wallet balances and transaction counts in ESP32 flash memory across power cycles.
* **Self-Hosted Web Console:** Runs a local Wi-Fi Access Point (`192.168.4.1`) serving an HTML, CSS and JavaScript telemetry dashboard that polls live hardware states via JSON every 350 ms, supports instant `+₹200` wallet top-ups and logs a live audit trail.
* **SPI Hardware Watchdog:** Continuously verifies RC522 communication (`0x91`/`0x92` firmware registers) and triggers `FAILSAFE` mode if wiring disconnects.

## Hardware Pinout

| ESP32 Pin | Component / Signal | Role |
| :--- | :--- | :--- |
| `G5` | RC522 `SDA (SS)` | SPI Chip Select |
| `G18` | RC522 `SCK` | SPI Clock |
| `G23` | RC522 `MOSI` | SPI Master Out Slave In |
| `G19` | RC522 `MISO` | SPI Master In Slave Out |
| `G22` | RC522 `RST` | RFID Reader Reset |
| `G14` | SG90 Servo Motor | PWM Barrier Control (`0°` Closed / `90°` Open) |
| `G25` | Green LED (`220 Ω` resistor) | Access Granted Indicator |
| `G26` | Red LED (`220 Ω` resistor) | Access Denied / Alarm Indicator |
| `G27` | IR Obstacle Sensor | Active-LOW Vehicle Clearance & Tailgate Detection |
| `G33` | Active Buzzer | Audible Feedback (1 Beep Valid, 3 Beeps Denied, 4 Beeps Tailgate) |

## Passive Components & Power Stability

* **2 × 220 Ω Resistors:** Connected in series with the Green (`G25`) and Red (`G26`) LEDs to limit GPIO current to ~6.5 mA.
* **1 × 470 µF – 1000 µF Electrolytic Capacitor (16V):** Placed across the `5V` and `GND` rails near the SG90 servo motor to absorb startup current spikes and prevent ESP32 brownouts.

## Tech Stack

* **Firmware:** Embedded C++ (Arduino Framework for ESP32)
* **Frontend Dashboard:** HTML5, CSS3, Vanilla JavaScript (ES6+ Fetch API)
* **Data & Storage:** JSON REST Endpoint (`/status`), ESP32 `Preferences` (NVS Flash)

## Setup & Usage

1. Install the **ESP32 Board Package** and the **MFRC522** and **ESP32Servo** libraries in the Arduino IDE.
2. Wire the peripherals according to the pinout table above and power the servo rail with a stable `5V` supply.
3. Open `Toll_Booth_Main.ino`, select **DOIT ESP32 DEVKIT V1** and upload the sketch.
4. Connect a laptop or phone to the ESP32 Wi-Fi Access Point and navigate to `http://192.168.4.1` to monitor live gate telemetry, top up tag balances and inspect the audit log.

## Validation Summary (12 Expo Trials)

* **Authorized Tags:** 8/8 Passed
* **Denied / Anti-Tailgate Cases:** 4/4 Blocked
* **Average Response Time:** 320 ms
* **Overall Success Rate:** 100%
