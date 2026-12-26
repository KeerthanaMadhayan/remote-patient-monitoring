# Remote Patient Risk Monitoring System (ESP32 + FreeRTOS)

A simulated patient monitoring system built on the ESP32 in the Wokwi simulator.
It reads vital signs and room conditions, sends them to two role-based Adafruit IO
dashboards over MQTT, and reacts to commands from the dashboards.

**Live simulation:** https://wokwi.com/projects/484364396094575617
**Report:** docs/Final_Internship_Report.pdf

## Features (6 tasks)
| # | Feature | Summary |
|---|---|---|
| 1 | Multi-sensor FreeRTOS design | Separate tasks for temperature, heart rate, SpO2, BP, environment, MQTT, alerts and display. Queues, mutex, semaphore and watchdog |
| 2 | Dual-role dashboards | Medical Staff and Facility Management dashboards, separate MQTT feeds, gauges with safe limits, alert feeds, one-minute summary |
| 3 | Smart medication dosage | Dose slider 0-100 mg/hr, safety levels, rate limiting, confirmation above 80, blinking red LED and buzzer |
| 4 | Remote bed elevation | Servo 0-90 degrees, smooth movement, preset modes and an automatic mode |
| 5 | Dynamic sampling rate | Slider 5-60 s and an automatic mode that speeds up during alerts |
| 6 | Offline detection | ONLINE / DEGRADED / OFFLINE states, local buffer, resync, exponential backoff |

## Pin map
| Device | Pin |
|---|---|
| Body DHT22 / Room DHT22 | GPIO 17 / 26 |
| Heart rate / SpO2 / Room O2 / AQI (potentiometers) | GPIO 34 / 35 / 32 / 33 |
| Alert LED / Dose LED / Buzzer | GPIO 27 / 25 / 4 |
| Servo | GPIO 18 |
| OLED SDA / SCL | GPIO 21 / 22 |
| Wi-Fi failure switch / MQTT failure switch | GPIO 14 / 13 |

## How to run
1. Open the Wokwi link above (or create an ESP32 project and copy `src/sketch.ino`,
   `wokwi/diagram.json` and `wokwi/libraries.txt`).
2. Create two free Adafruit IO accounts: one for the medical role, one for the facility role.
3. Create the feeds below and the dashboard blocks (gauges, indicators, sliders, toggles).
4. Put your own usernames and keys at the top of `sketch.ino`
   (`USER_A`, `KEY_A`, `USER_B`, `KEY_B`). Never commit real keys.
5. Press Play.

### Feeds
- Account A (medical): temperature, heartrate, spo2, systolic, diastolic, patientalert,
  summary, samplerate, dosage, dosageconfirm
- Account B (facility): roomtemp, roomhum, oxygen, aqi, facilityalert, summary,
  autosampling, bedangle, bedmode, devicestatus

## Known limitations
- All values except temperature are simulated; nothing is medical-grade.
- Dashboard toggles are not restored after a restart.
- Stored readings reach the cloud with their arrival time after an outage.
- Free Adafruit IO limits (10 feeds, 30 values per minute) shaped the design.

Author: Keerthana M, ECE (2nd year)
