#include <WiFi.h>
#include <PubSubClient.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include "DHT.h"
#include <esp_task_wdt.h>
#include <ESP32Servo.h>

// ---------- pins ----------
#define LED_PIN      27
#define HR_PIN       34
#define SPO2_PIN     35
#define O2_PIN       32
#define AQI_PIN      33
#define WIFI_SW_PIN  14    // switch: simulates Wi-Fi loss
#define MQTT_SW_PIN  13    // switch: simulates MQTT failure
#define SERVO_PIN    18
#define BUZZER_PIN   4
#define DOSE_LED_PIN 25

// ---------- safe limits ----------
#define TEMP_LIMIT   38.0   // body temperature (C)
#define HR_LIMIT     100    // heart rate (bpm)
#define SPO2_LIMIT   92     // blood oxygen (%), alert BELOW this
#define ROOMT_LIMIT  30.0   // room temperature (C)
#define O2_LOW       19.5   // room oxygen (%), alert outside this range
#define O2_HIGH      23.5
#define AQI_LIMIT    100    // air quality index

// ---------- Adafruit accounts (fill in, keep private) ----------
#define USER_A "YOUR_MEDICAL_USERNAME"
#define KEY_A   "YOUR_MEDICAL_KEY"
#define USER_B "YOUR_FACILITY_USERNAME"
#define KEY_B  "YOUR_FACILITY_KEY"

#define MEDICAL     0
#define FACILITY    1
#define SEND_GAP_MS 2200    // keeps each account under 30 values per minute
#define DOSE_STEP   10      // max dose increase per second (mg/hr)
#define BUFFER_SIZE 60      // readings stored per account while offline

void onMessage(char* topic, byte* payload, unsigned int len);

DHT dhtBody(17, DHT22);
DHT dhtRoom(26, DHT22);
Adafruit_SSD1306 display(128, 64, &Wire, -1);
Servo bedServo;

WiFiClient espA, espB;
PubSubClient clientA(espA), clientB(espB);

struct Reading {
  char feed[16];
  float value;
  bool isText;
  char text[48];
};

struct Account {
  const char* user;
  const char* key;
  const char* id;
  PubSubClient* client;
  QueueHandle_t q;
  uint32_t lastSend;
  uint32_t lastTry;
};
Account acct[2];

SemaphoreHandle_t serialMutex;
SemaphoreHandle_t alertSem;

// alert flags
volatile bool tempAlert = false, hrAlert = false, spo2Alert = false;
volatile bool roomTAlert = false, o2Alert = false, aqiAlert = false;
volatile bool patientAlert = false, facilityAlert = false;
volatile bool mqttOk[2] = {false, false};

// latest values for the OLED and the summary
volatile float curTemp = 0, curHR = 0, curSpo2 = 0, curSys = 0, curDia = 0;
volatile float curRoomT = 0, curRoomH = 0, curO2 = 0, curAqi = 0;

// sampling control (slider and toggle from the dashboard)
volatile int  sampleSec = 15;          // interval chosen on the slider (5 to 60 s)
volatile bool autoMode  = false;       // automatic mode

// medication dosage
volatile int  doseTarget    = 0;       // dose chosen on the dashboard (0 to 100 mg/hr)
volatile int  doseNow       = 0;       // dose actually delivered (ramps toward the target)
volatile bool doseConfirmed = false;   // confirmation switch

// bed control
volatile int bedAngleTarget = 0;       // angle from the dashboard slider (0 to 90)
volatile int bedMode        = 0;       // 0 manual, 1 sleep, 2 breathing, 3 emergency, 4 auto
volatile int bedNow         = 0;       // angle the bed is at right now

// network state
volatile int  netState = 0;            // 0 ONLINE, 1 DEGRADED, 2 OFFLINE
volatile bool netBuzz  = false;        // true while the network alarm is sounding

void logLine(const char* name, float value, const char* note) {
  xSemaphoreTake(serialMutex, portMAX_DELAY);
  Serial.print(name);
  Serial.print(": ");
  Serial.print(value);
  Serial.println(note);
  xSemaphoreGive(serialMutex);
}

// Interval in use right now
int currentInterval() {
  if (autoMode) return (patientAlert || facilityAlert) ? 5 : 15;
  return sampleSec;
}

const char* doseLevel(int d) {
  if (d > 80)  return "CRITICAL";
  if (d >= 60) return "WARNING";
  return "NORMAL";
}

const char* netName(int s) {
  return s == 0 ? "ONLINE" : (s == 1 ? "DEGRADED" : "OFFLINE");
}

// Waits the chosen interval, re-checking it every second (non-blocking for other tasks)
void waitSample() {
  int waited = 0;
  while (waited < currentInterval()) {
    vTaskDelay(1000 / portTICK_PERIOD_MS);
    waited++;
    esp_task_wdt_reset();
  }
}

// Runs when a slider or toggle value arrives from Adafruit
void onMessage(char* topic, byte* payload, unsigned int len) {
  logLine(topic, len, "  <- message arrived");
  char buf[16];
  unsigned int n = (len < 15) ? len : 15;
  memcpy(buf, payload, n);
  buf[n] = 0;
  String t = String(topic);
  bool on = (buf[0] == '1' || strncmp(buf, "ON", 2) == 0 || strncmp(buf, "on", 2) == 0);

  if (t.indexOf("/samplerate") >= 0) {
    int v = atoi(buf);
    if (v < 5) v = 5;
    if (v > 60) v = 60;
    sampleSec = v;
    logLine("Sampling interval (s)", v, "");
  } else if (t.indexOf("/autosampling") >= 0) {
    autoMode = on;
    logLine("Auto mode", autoMode ? 1 : 0, "");
  } else if (t.indexOf("/dosageconfirm") >= 0) {
    doseConfirmed = on;
    logLine("Dose confirm", doseConfirmed ? 1 : 0, "");
  } else if (t.indexOf("/dosage") >= 0) {
    int v = atoi(buf);
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    doseTarget = v;
    logLine("Dose target (mg/hr)", v, "");
  } else if (t.indexOf("/bedmode") >= 0) {
    int v = atoi(buf);
    if (v < 0) v = 0;
    if (v > 4) v = 4;
    bedMode = v;
    logLine("Bed mode", v, "");
  } else if (t.indexOf("/bedangle") >= 0) {
    int v = atoi(buf);
    if (v < 0) v = 0;
    if (v > 90) v = 90;
    bedAngleTarget = v;
    logLine("Bed angle target", v, "");
  }
}

void sendToQueue(int a, const char* feed, float value) {
  Reading r;
  strncpy(r.feed, feed, sizeof(r.feed) - 1);
  r.feed[sizeof(r.feed) - 1] = 0;
  r.value = value;
  r.isText = false;
  r.text[0] = 0;
  if (xQueueSend(acct[a].q, &r, 0) != pdTRUE) {   // queue full: drop the oldest
    Reading old;
    xQueueReceive(acct[a].q, &old, 0);
    xQueueSend(acct[a].q, &r, 0);
  }
}

void sendTextToQueue(int a, const char* feed, const char* text) {
  Reading r;
  strncpy(r.feed, feed, sizeof(r.feed) - 1);
  r.feed[sizeof(r.feed) - 1] = 0;
  r.value = 0;
  r.isText = true;
  strncpy(r.text, text, sizeof(r.text) - 1);
  r.text[sizeof(r.text) - 1] = 0;
  xQueueSend(acct[a].q, &r, 0);
}

// change a flag and ring the alert bell only if the state changed
void setFlag(volatile bool &flag, bool now) {
  if (now != flag) {
    flag = now;
    xSemaphoreGive(alertSem);
  }
}

// ---------- MEDICAL tasks (account A) ----------
void tempTask(void *p) {
  dhtBody.begin();
  esp_task_wdt_add(NULL);
  while (true) {
    float t = dhtBody.readTemperature();
    if (!isnan(t)) {
      curTemp = t;
      setFlag(tempAlert, t > TEMP_LIMIT);
      sendToQueue(MEDICAL, "temperature", t);
    }
    esp_task_wdt_reset();
    waitSample();
  }
}

void ecgTask(void *p) {
  esp_task_wdt_add(NULL);
  while (true) {
    float hr = map(analogRead(HR_PIN), 0, 4095, 40, 160);
    curHR = hr;
    setFlag(hrAlert, hr > HR_LIMIT);
    sendToQueue(MEDICAL, "heartrate", hr);
    esp_task_wdt_reset();
    waitSample();
  }
}

void spo2Task(void *p) {
  esp_task_wdt_add(NULL);
  while (true) {
    float s = map(analogRead(SPO2_PIN), 0, 4095, 85, 100);
    curSpo2 = s;
    setFlag(spo2Alert, s < SPO2_LIMIT);
    sendToQueue(MEDICAL, "spo2", s);
    esp_task_wdt_reset();
    waitSample();
  }
}

void bpTask(void *p) {
  esp_task_wdt_add(NULL);
  while (true) {
    float sys = random(110, 130);
    float dia = random(70, 85);
    curSys = sys;
    curDia = dia;
    sendToQueue(MEDICAL, "systolic", sys);
    sendToQueue(MEDICAL, "diastolic", dia);
    esp_task_wdt_reset();
    waitSample();
  }
}

// ---------- FACILITY task (account B) ----------
void envTask(void *p) {
  dhtRoom.begin();
  esp_task_wdt_add(NULL);
  while (true) {
    float t = dhtRoom.readTemperature();
    float h = dhtRoom.readHumidity();
    float o2  = 15.0 + analogRead(O2_PIN) * (10.0 / 4095.0);   // 15 to 25 %
    float aqi = map(analogRead(AQI_PIN), 0, 4095, 0, 200);

    curO2 = o2;
    curAqi = aqi;
    setFlag(o2Alert,  (o2 < O2_LOW || o2 > O2_HIGH));
    setFlag(aqiAlert, aqi > AQI_LIMIT);
    sendToQueue(FACILITY, "oxygen", o2);
    sendToQueue(FACILITY, "aqi", aqi);

    if (!isnan(t) && !isnan(h)) {
      curRoomT = t;
      curRoomH = h;
      setFlag(roomTAlert, t > ROOMT_LIMIT);
      sendToQueue(FACILITY, "roomtemp", t);
      sendToQueue(FACILITY, "roomhum", h);
    }
    esp_task_wdt_reset();
    vTaskDelay(30000 / portTICK_PERIOD_MS);
  }
}

// ---------- summary: one-minute average / min / max, sent as text ----------
void summaryTask(void *p) {
  esp_task_wdt_add(NULL);
  while (true) {
    const int N = 12;                       // 12 samples x 5 s = 1 minute
    float hrSum = 0, hrMin = 999, hrMax = 0, tSum = 0, o2Sum = 0, aqiMax = 0;
    for (int i = 0; i < N; i++) {
      float hr = curHR;
      hrSum += hr;
      if (hr < hrMin) hrMin = hr;
      if (hr > hrMax) hrMax = hr;
      tSum  += curTemp;
      o2Sum += curO2;
      if (curAqi > aqiMax) aqiMax = curAqi;
      esp_task_wdt_reset();
      vTaskDelay(5000 / portTICK_PERIOD_MS);
    }
    char msg[48];
    snprintf(msg, sizeof(msg), "HR avg %.0f min %.0f max %.0f | T avg %.1f",
             hrSum / N, hrMin, hrMax, tSum / N);
    sendTextToQueue(MEDICAL, "summary", msg);

    snprintf(msg, sizeof(msg), "O2 avg %.1f | AQI max %.0f", o2Sum / N, aqiMax);
    sendTextToQueue(FACILITY, "summary", msg);
  }
}

void subscribeFeed(Account &a, const char* feed) {
  char topic[64];
  snprintf(topic, sizeof(topic), "%s/feeds/%s", a.user, feed);
  bool s = a.client->subscribe(topic);
  logLine(topic, s, "  subscribed");
}

// ------------------------- MQTT ------------------------------
uint32_t retryMs[2] = {2000, 2000};     // reconnect wait for each account (backoff)

void mqttTask(void *p) {
  esp_task_wdt_add(NULL);
  Reading r, tmp;
  uint32_t lastWifiTry = 0;
  uint32_t wifiRetryMs = 2000;
  while (true) {
    bool wifiDown = (digitalRead(WIFI_SW_PIN) == LOW);   // simulated Wi-Fi loss
    bool mqttDown = (digitalRead(MQTT_SW_PIN) == LOW);   // simulated cloud failure

    // Wi-Fi: retry with a growing wait
    if (wifiDown) {
      if (WiFi.status() == WL_CONNECTED) WiFi.disconnect();
    } else if (WiFi.status() != WL_CONNECTED) {
      if (millis() - lastWifiTry > wifiRetryMs) {
        lastWifiTry = millis();
        WiFi.begin("Wokwi-GUEST", "", 6);
        logLine("Wi-Fi retry, next in (s)", wifiRetryMs / 1000.0, "");
        wifiRetryMs = wifiRetryMs * 2;
        if (wifiRetryMs > 30000) wifiRetryMs = 30000;
      }
    } else {
      wifiRetryMs = 2000;
    }
    bool wifiOk = (WiFi.status() == WL_CONNECTED);

    for (int i = 0; i < 2; i++) {
      Account &a = acct[i];

      if (!wifiOk) {                                      // no Wi-Fi: just keep buffering
        if (a.client->connected()) a.client->disconnect();
        mqttOk[i] = false;
        continue;
      }

      if (mqttDown) {                                     // simulated cloud failure
        if (a.client->connected()) a.client->disconnect();
        mqttOk[i] = false;
        if (millis() - a.lastTry > retryMs[i]) {
          a.lastTry = millis();
          retryMs[i] = retryMs[i] * 2;                    // exponential backoff
          if (retryMs[i] > 30000) retryMs[i] = 30000;
          logLine(i == MEDICAL ? "MQTT medical backoff" : "MQTT facility backoff",
                  retryMs[i] / 1000.0, " s until next try");
        }
        continue;
      }

      if (!a.client->connected()) {
        mqttOk[i] = false;
        if (millis() - a.lastTry > retryMs[i]) {
          a.lastTry = millis();
          logLine(i == MEDICAL ? "MQTT medical" : "MQTT facility", 0, " connecting...");
          if (a.client->connect(a.id, a.user, a.key)) {
            retryMs[i] = 2000;                            // success: reset the backoff
            if (i == MEDICAL) {
              subscribeFeed(a, "samplerate");
              subscribeFeed(a, "dosage");
              subscribeFeed(a, "dosageconfirm");
            } else {
              subscribeFeed(a, "autosampling");
              subscribeFeed(a, "bedangle");
              subscribeFeed(a, "bedmode");
            }
          } else {
            retryMs[i] = retryMs[i] * 2;
            if (retryMs[i] > 30000) retryMs[i] = 30000;
          }
        }
      } else {
        mqttOk[i] = true;
        a.client->loop();
        if (millis() - a.lastSend >= SEND_GAP_MS &&
            xQueuePeek(a.q, &r, 0) == pdTRUE) {           // look at the oldest, don't remove yet
          char topic[64], msg[64];
          snprintf(topic, sizeof(topic), "%s/feeds/%s", a.user, r.feed);
          if (r.isText) snprintf(msg, sizeof(msg), "%s", r.text);
          else          snprintf(msg, sizeof(msg), "%.1f", r.value);
          bool ok = a.client->publish(topic, msg);
          a.lastSend = millis();
          if (ok) xQueueReceive(a.q, &tmp, 0);            // remove only after a successful send

          xSemaphoreTake(serialMutex, portMAX_DELAY);
          Serial.print(r.feed);
          Serial.print(": ");
          Serial.print(msg);
          Serial.println(ok ? "  sent" : "  FAILED (kept in buffer)");
          xSemaphoreGive(serialMutex);
        }
      }
    }
    esp_task_wdt_reset();
    vTaskDelay(50 / portTICK_PERIOD_MS);
  }
}

// ---------- alert task: sleeps until the bell rings ----------
void alertTask(void *p) {
  pinMode(LED_PIN, OUTPUT);
  while (true) {
    xSemaphoreTake(alertSem, portMAX_DELAY);
    patientAlert  = tempAlert || hrAlert || spo2Alert;
    facilityAlert = roomTAlert || o2Alert || aqiAlert;
    digitalWrite(LED_PIN, (patientAlert || facilityAlert) ? HIGH : LOW);

    sendToQueue(MEDICAL,  "patientalert",  patientAlert ? 1 : 0);
    sendToQueue(FACILITY, "facilityalert", facilityAlert ? 1 : 0);

    xSemaphoreTake(serialMutex, portMAX_DELAY);
    Serial.print("ALERT  patient: ");
    Serial.print(patientAlert ? "ON" : "off");
    Serial.print("  facility: ");
    Serial.println(facilityAlert ? "ON" : "off");
    xSemaphoreGive(serialMutex);
  }
}

// ---------- OLED display ----------
void displayTask(void *p) {
  Wire.begin(21, 22);
  if (!display.begin(SSD1306_SWITCHCAPVCC, 0x3C)) {
    Serial.println("OLED not found");
    vTaskDelete(NULL);
  }
  display.setTextColor(SSD1306_WHITE);
  display.setTextSize(1);
  while (true) {
    display.clearDisplay();
    display.setCursor(0, 0);
    display.printf("T:%.1f HR:%.0f O2:%.0f", (float)curTemp, (float)curHR, (float)curSpo2);
    display.setCursor(0, 8);
    display.printf("BP:%.0f/%.0f Bed:%d%s", (float)curSys, (float)curDia, (int)bedNow, bedMode == 4 ? "A" : "");
    display.setCursor(0, 16);
    display.printf("Room: %.1fC %.0f%%", (float)curRoomT, (float)curRoomH);
    display.setCursor(0, 24);
    display.printf("Air O2:%.1f AQI:%.0f", (float)curO2, (float)curAqi);
    display.setCursor(0, 32);
    if (patientAlert && facilityAlert) display.print("PAT+FAC ALERT");
    else if (patientAlert)             display.print("PATIENT ALERT");
    else if (facilityAlert)            display.print("FACILITY ALERT");
    else                               display.print("Status: normal");

    display.setCursor(0, 40);
    int waiting = uxQueueMessagesWaiting(acct[MEDICAL].q) + uxQueueMessagesWaiting(acct[FACILITY].q);
    if (netState != 0)    display.printf("LOGGING OFFLINE %d", waiting);
    else if (waiting > 8) display.printf("SYNCING %d left", waiting);
    else display.printf("Every %ds %s  %s%s", currentInterval(), autoMode ? "AUTO" : "MAN",
                        mqttOk[MEDICAL] ? "A" : "-", mqttOk[FACILITY] ? "B" : "-");

    display.setCursor(0, 48);
    display.printf("Dose:%d/%d %s", (int)doseNow, (int)doseTarget, doseLevel(doseNow));
    display.setCursor(0, 56);
    if (doseTarget > 80 && !doseConfirmed) display.print("CONFIRM NEEDED!");
    else if (doseConfirmed)                display.print("Confirm: ON");
    else                                   display.printf("Net: %s", netName(netState));
    display.display();
    vTaskDelay(1000 / portTICK_PERIOD_MS);
  }
}

// Resends the alert state every 15 s so the dashboard indicators never go stale
void statusTask(void *p) {
  while (true) {
    vTaskDelay(15000 / portTICK_PERIOD_MS);
    sendToQueue(MEDICAL,  "patientalert",  patientAlert ? 1 : 0);
    sendToQueue(FACILITY, "facilityalert", facilityAlert ? 1 : 0);
  }
}

// Buzzer helpers (work with both versions of the ESP32 software)
void buzzOn() {
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  tone(BUZZER_PIN, 1000);
#else
  ledcWriteTone(0, 1000);
#endif
}
void buzzOff() {
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  noTone(BUZZER_PIN);
#else
  ledcWriteTone(0, 0);
#endif
}

// Dose task: ramps the dose and drives the critical alarm
void doseTask(void *p) {
  pinMode(DOSE_LED_PIN, OUTPUT);
  pinMode(BUZZER_PIN, OUTPUT);
#if ESP_ARDUINO_VERSION_MAJOR < 3
  ledcSetup(0, 2000, 8);
  ledcAttachPin(BUZZER_PIN, 0);
#endif
  bool blink = false;
  int tick = 0;
  while (true) {
    // a dose above 80 is allowed only after confirmation
    int allowed = doseTarget;
    if (allowed > 80 && !doseConfirmed) allowed = 80;

    if (tick % 5 == 0) {                         // once per second
      if (doseNow < allowed) {
        doseNow = doseNow + DOSE_STEP;           // rate limit: climb slowly
        if (doseNow > allowed) doseNow = allowed;
      } else if (doseNow > allowed) {
        doseNow = allowed;                       // lowering is allowed at once
      }
    }

    if (doseNow > 80) {                          // CRITICAL: fast blink and beep
      blink = !blink;
      digitalWrite(DOSE_LED_PIN, blink ? HIGH : LOW);
      if (blink) buzzOn(); else buzzOff();
    } else {
      digitalWrite(DOSE_LED_PIN, LOW);
      if (!netBuzz) buzzOff();
      blink = false;
    }
    tick++;
    vTaskDelay(200 / portTICK_PERIOD_MS);
  }
}

// Angle the bed should go to, from the mode and the patient's condition
int bedGoal() {
  switch (bedMode) {
    case 1:  return 10;               // sleeping
    case 2:  return 45;               // breathing support
    case 3:  return 90;               // emergency
    case 4:                           // auto: follow the patient's condition
      if (curSpo2 < 88 || curHR > 130) return 90;
      if (patientAlert)                return 45;
      return 10;
    default: return bedAngleTarget;   // manual: follow the slider
  }
}

// Bed task: moves the servo one degree at a time (smooth and safe)
void bedTask(void *p) {
  bedServo.attach(SERVO_PIN);
  bedServo.write(0);
  Serial.println("Bed task started");
  while (true) {
    int goal = bedGoal();
    if (bedNow != goal) {
      if (bedNow < goal) bedNow++;
      else               bedNow--;
      bedServo.write(bedNow);
      if (bedNow == goal) logLine("Bed reached", bedNow, "");
    }
    bool fast = (bedMode == 3) || (bedMode == 4 && goal == 90);
    vTaskDelay((fast ? 15 : 50) / portTICK_PERIOD_MS);
  }
}

// Network task: works out the state and drives the failure beeps
void netTask(void *p) {
  int last = -1;
  int t = 0;
  while (true) {
    bool wifiOk = (WiFi.status() == WL_CONNECTED);
    int s;
    if (!wifiOk)                                     s = 2;   // OFFLINE
    else if (!(mqttOk[MEDICAL] && mqttOk[FACILITY])) s = 1;   // DEGRADED
    else                                             s = 0;   // ONLINE

    if (s != last) {                             // state changed
      last = s;
      netState = s;
      logLine("Network state", s, s == 0 ? "  ONLINE" : (s == 1 ? "  DEGRADED" : "  OFFLINE"));
      sendTextToQueue(FACILITY, "devicestatus", netName(s));
    }

    // buzzer pattern, repeated every 4 s (40 ticks of 100 ms)
    bool want = false;
    if (s == 2)      want = (t < 10);                          // one long beep
    else if (s == 1) want = (t < 2) || (t >= 4 && t < 6);      // two short beeps
    netBuzz = want && (doseNow <= 80);                         // dose alarm has priority
    if (doseNow <= 80) { if (want) buzzOn(); else buzzOff(); }
    t = (t + 1) % 40;
    vTaskDelay(100 / portTICK_PERIOD_MS);
  }
}

void setup() {
  Serial.begin(115200);
  Serial.println("Starting...");

#if ESP_ARDUINO_VERSION_MAJOR >= 3
  esp_task_wdt_config_t cfg = {90000, 0, true};   // 90 s: sensors can wait up to 60 s
  esp_task_wdt_reconfigure(&cfg);
#else
  esp_task_wdt_init(90, true);
#endif

  WiFi.mode(WIFI_STA);
  WiFi.begin("Wokwi-GUEST", "", 6);
  int tries = 0;
  while (WiFi.status() != WL_CONNECTED && tries < 40) {
    delay(500);
    Serial.print(".");
    tries++;
  }
  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("\nWiFi connected");
  } else {
    Serial.println("\nWiFi FAILED, restarting...");
    ESP.restart();
  }

  clientA.setServer("io.adafruit.com", 1883);
  clientB.setServer("io.adafruit.com", 1883);
  clientA.setSocketTimeout(5);
  clientB.setSocketTimeout(5);
  clientA.setCallback(onMessage);
  clientB.setCallback(onMessage);

  serialMutex = xSemaphoreCreateMutex();
  alertSem    = xSemaphoreCreateBinary();

  acct[MEDICAL]  = { USER_A, KEY_A, "esp32-medical-456",  &clientA, xQueueCreate(BUFFER_SIZE, sizeof(Reading)), 0, 0 };
  acct[FACILITY] = { USER_B, KEY_B, "esp32-facility-456", &clientB, xQueueCreate(BUFFER_SIZE, sizeof(Reading)), 0, 0 };

  pinMode(WIFI_SW_PIN, INPUT_PULLUP);
  pinMode(MQTT_SW_PIN, INPUT_PULLUP);

  xTaskCreate(tempTask,    "Temp",    4096, NULL, 1, NULL);
  xTaskCreate(ecgTask,     "ECG",     4096, NULL, 1, NULL);
  xTaskCreate(spo2Task,    "SpO2",    4096, NULL, 1, NULL);
  xTaskCreate(bpTask,      "BP",      4096, NULL, 1, NULL);
  xTaskCreate(envTask,     "Env",     4096, NULL, 1, NULL);
  xTaskCreate(displayTask, "Display", 4096, NULL, 1, NULL);
  xTaskCreate(mqttTask,    "MQTT",    8192, NULL, 2, NULL);
  xTaskCreate(alertTask,   "Alert",   3072, NULL, 3, NULL);
  xTaskCreate(summaryTask, "Summary", 4096, NULL, 1, NULL);
  xTaskCreate(statusTask,  "Status",  3072, NULL, 1, NULL);
  xTaskCreate(doseTask,    "Dose",    3072, NULL, 2, NULL);
  xTaskCreate(bedTask,     "Bed",     3072, NULL, 2, NULL);
  xTaskCreate(netTask,     "Net",     3072, NULL, 2, NULL);

  xSemaphoreGive(alertSem);   // sends the first alert state (0 or 1) at start-up
  Serial.println("Tasks created");
}

void loop() {
  vTaskDelay(1000 / portTICK_PERIOD_MS);
}