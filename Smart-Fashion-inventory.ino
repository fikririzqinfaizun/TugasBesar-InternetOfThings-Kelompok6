#include <WiFi.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include "esp_system.h"

// 1. WIFI & SERVER LARAVEL (IP PERMANEN MOBILE HOTSPOT WINDOWS 11)
const char* ssid        = "IOT-PRESENTASI";
const char* password    = "12345678";
const char* serverUrl   = "http://192.168.137.1:8000/api/inventory/update";
const char* realtimeUrl = "http://192.168.137.1:8000/api/inventory/realtime";

// 2. PIN HARDWARE (SENSOR DI GPIO 32 AGAR STABIL)
#define PIN_ENA     25
#define PIN_IN1     26
#define PIN_IN2     27
#define PIN_IR      32
#define PIN_ENCODER 35

#define LED_RAK_A   15
#define LED_RAK_B   18
#define LED_RAK_C   19

// Sensor IR fisik Anda adalah tipe Active HIGH (1 saat mendeteksi benda)
#define IR_ACTIVE_STATE HIGH

// 3. VARIABEL PID
volatile unsigned long encoderPulseCount = 0;
unsigned long lastRPMCalcTime = 0;
const double deltaT = 0.2;
double rawRPM = 0.0, currentRPM = 0.0, targetRPM = 50.0;
double Kp = 1.8, Ki = 0.35, Kd = 0.08;
double errorNow = 0.0, errorPrev = 0.0, integralSum = 0.0, derivativeErr = 0.0;
int motorPWM = 160;

// 4. KAPASITAS & SENSOR
volatile int clothesCount = 0;
volatile bool isOverflow = false;
volatile unsigned long lastSendActivityTime = 0;

const int MAX_CAPACITY = 15;
const int TOTAL_RACKS = 3;
const int MAX_TOTAL_CAPACITY = 45;

bool irLastState = !IR_ACTIVE_STATE;
unsigned long lastIRTriggerTime = 0;
const unsigned long IR_DEBOUNCE = 250;

const unsigned long LED_BLINK_INTERVAL = 250;
unsigned long lastLEDBlinkTime = 0;
bool ledBlinkState = false;

Preferences preferences;
const int MAX_PENDING_EVENTS = 45;

struct PendingEvent {
  String eventId;
  float rpm;
  int totalItem;
  int slotRak;
  String rakCode;
};

PendingEvent pendingEvents[MAX_PENDING_EVENTS];
int queueHead = 0, queueTail = 0, queueCount = 0;
SemaphoreHandle_t stateMutex = NULL;

void IRAM_ATTR encoderISR() { encoderPulseCount++; }

String getKodeRak(int count) {
  int idx = ((count - 1) / MAX_CAPACITY) % TOTAL_RACKS;
  if (idx == 0) return "RAK-A";
  if (idx == 1) return "RAK-B";
  return "RAK-C";
}

// ATURAN LED: <15 ON | ==15 MATI | >15 (MASUK RAK BERIKUTNYA) BLINK | ==45 SEMUA MATI | >45 SEMUA BLINK
void updateLEDStatus(int count, bool overflow) {
  int isiA = min(count, MAX_CAPACITY);
  int isiB = constrain(count - MAX_CAPACITY, 0, MAX_CAPACITY);
  int isiC = constrain(count - (MAX_CAPACITY * 2), 0, MAX_CAPACITY);

  bool blinkA = overflow || (count > 15 && count < 45);
  bool blinkB = overflow || (count > 30 && count < 45);
  bool blinkC = overflow;

  if (!blinkA) digitalWrite(LED_RAK_A, (isiA == MAX_CAPACITY) ? LOW : HIGH);
  if (!blinkB) digitalWrite(LED_RAK_B, (isiB == MAX_CAPACITY) ? LOW : HIGH);
  if (!blinkC) digitalWrite(LED_RAK_C, (isiC == MAX_CAPACITY) ? LOW : HIGH);

  Serial.printf("[LED] Total:%d | A:%d/15 (%s) | B:%d/15 (%s) | C:%d/15 (%s)\n",
    count,
    isiA, blinkA ? "BLINK" : (isiA == 15 ? "MATI" : "ON"),
    isiB, blinkB ? "BLINK" : (isiB == 15 ? "MATI" : "ON"),
    isiC, blinkC ? "BLINK" : (isiC == 15 ? "MATI" : "ON"));
}

void updateLEDBlink(unsigned long now, bool overflow) {
  int c = (int)clothesCount;
  bool blinkA = overflow || (c > 15 && c < 45);
  bool blinkB = overflow || (c > 30 && c < 45);
  bool blinkC = overflow;

  if (!blinkA && !blinkB && !blinkC) return;

  if (now - lastLEDBlinkTime >= LED_BLINK_INTERVAL) {
    lastLEDBlinkTime = now;
    ledBlinkState = !ledBlinkState;
    uint8_t val = ledBlinkState ? HIGH : LOW;

    if (blinkA) digitalWrite(LED_RAK_A, val);
    if (blinkB) digitalWrite(LED_RAK_B, val);
    if (blinkC) digitalWrite(LED_RAK_C, val);
  }
}
String buatEventId() {
  uint64_t r = ((uint64_t)esp_random() << 32) | esp_random();
  String mac = WiFi.macAddress();
  mac.replace(":", "");
  char buf[17];
  snprintf(buf, sizeof(buf), "%016llX", (unsigned long long)r);
  return "ESP32-" + mac + "-" + String(buf);
}

String qKey(const char* p, int s) { return String(p) + String(s); }

void simpanEventNVS(int s, const PendingEvent& e) {
  preferences.putString(qKey("id", s).c_str(), e.eventId);
  preferences.putFloat(qKey("rpm", s).c_str(), e.rpm);
  preferences.putInt(qKey("cnt", s).c_str(), e.totalItem);
  preferences.putInt(qKey("slt", s).c_str(), e.slotRak);
  preferences.putString(qKey("rak", s).c_str(), e.rakCode);
}

void hapusEventNVS(int s) {
  preferences.remove(qKey("id", s).c_str());
  preferences.remove(qKey("rpm", s).c_str());
  preferences.remove(qKey("cnt", s).c_str());
  preferences.remove(qKey("slt", s).c_str());
  preferences.remove(qKey("rak", s).c_str());
}

void jalankanResetTotalESP32() {
  if (stateMutex != NULL) xSemaphoreTake(stateMutex, portMAX_DELAY);
  preferences.clear();
  preferences.putBool("clean_v19", true);
  preferences.putInt("head", 0);
  preferences.putInt("tail", 0);
  preferences.putInt("count", 0);
  preferences.putInt("clothes", 0);
  preferences.putBool("ovf", false);

  queueHead = queueTail = queueCount = 0;
  clothesCount = 0;
  isOverflow = false;
  for (int i = 0; i < MAX_PENDING_EVENTS; i++) pendingEvents[i] = PendingEvent();
  if (stateMutex != NULL) xSemaphoreGive(stateMutex);

  updateLEDStatus(0, false);
  Serial.println("[RESET] Memori bersih -> 0! Semua LED menyala siap.");
}

bool tambahAntrean(double rpm, int totalItem, int slotRak, String rakCode) {
  if (xSemaphoreTake(stateMutex, portMAX_DELAY) != pdTRUE) return false;
  if (queueCount >= MAX_PENDING_EVENTS) {
    queueHead = (queueHead + 1) % MAX_PENDING_EVENTS;
    queueCount--;
  }

  PendingEvent e;
  e.eventId   = buatEventId();
  e.rpm       = (float)rpm;
  e.totalItem = totalItem;
  e.slotRak   = slotRak;
  e.rakCode   = rakCode;

  simpanEventNVS(queueTail, e);
  pendingEvents[queueTail] = e;
  queueTail = (queueTail + 1) % MAX_PENDING_EVENTS;
  queueCount++;
  lastSendActivityTime = millis();

  preferences.putInt("head", queueHead);
  preferences.putInt("tail", queueTail);
  preferences.putInt("count", queueCount);
  xSemaphoreGive(stateMutex);
  return true;
}

void hapusAntreanPertama(const String& eventId) {
  if (xSemaphoreTake(stateMutex, portMAX_DELAY) != pdTRUE) return;
  if (queueCount > 0 && pendingEvents[queueHead].eventId == eventId) {
    int slotLama = queueHead;
    queueHead = (queueHead + 1) % MAX_PENDING_EVENTS;
    queueCount--;
    preferences.putInt("head", queueHead);
    preferences.putInt("count", queueCount);
    pendingEvents[slotLama] = PendingEvent();
    hapusEventNVS(slotLama);
  }
  xSemaphoreGive(stateMutex);
}

void taskKirimLaravel(void* parameter) {
  unsigned long lastSyncCheck = 0;

  for (;;) {
    if (WiFi.status() != WL_CONNECTED) {
      WiFi.reconnect();
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }

    PendingEvent event;
    bool adaEvent = false;

    if (xSemaphoreTake(stateMutex, portMAX_DELAY) == pdTRUE) {
      if (queueCount > 0) {
        event = pendingEvents[queueHead];
        adaEvent = true;
      }
      xSemaphoreGive(stateMutex);
    }

    if (adaEvent) {
      WiFiClient client;
      client.setNoDelay(true);
      HTTPClient http;
      http.begin(client, serverUrl);
      http.setTimeout(3000);
      http.addHeader("Content-Type", "application/json");
      http.addHeader("Accept", "application/json");

      String payload = "{\"event_id\":\"" + event.eventId +
                       "\",\"kecepatan_rpm\":" + String(event.rpm, 1) +
                       ",\"total_count\":" + String(event.totalItem) +
                       ",\"slot\":" + String(event.slotRak) +
                       ",\"rak_code\":\"" + event.rakCode + "\"}";

      unsigned long t0 = millis();
      int code = http.POST(payload);
      http.end();

      if (code >= 200 && code < 300) {
        Serial.printf("[LARAVEL OK] %lums | Item #%d -> %s\n",
          millis() - t0, event.totalItem, event.rakCode.c_str());
        hapusAntreanPertama(event.eventId);
      } else {
        Serial.printf("[LARAVEL ERROR] HTTP %d\n", code);
        vTaskDelay(pdMS_TO_TICKS(200));
      }
      continue;
    }

    if (millis() - lastSyncCheck >= 5000 && millis() - lastSendActivityTime >= 4000) {
      lastSyncCheck = millis();
      HTTPClient http;
      http.begin(realtimeUrl);
      http.setTimeout(3000);
      http.addHeader("Accept", "application/json");
      int code = http.GET();
      if (code == 200) {
        String body = http.getString();
        int idxTotals = body.indexOf("\"totals\":");
        int idxAktif = body.indexOf("\"stok_aktif_rak\":", idxTotals != -1 ? idxTotals : 0);
        if (idxAktif != -1) {
          int start = idxAktif + 17;
          int end = body.indexOf(",", start);
          if (end == -1) end = body.indexOf("}", start);
          int serverAktif = body.substring(start, end).toInt();

          if (serverAktif == 0 && (clothesCount > 0 || isOverflow)) {
            jalankanResetTotalESP32();
          } else if (serverAktif != clothesCount) {
            if (xSemaphoreTake(stateMutex, portMAX_DELAY) == pdTRUE) {
              clothesCount = constrain(serverAktif, 0, MAX_TOTAL_CAPACITY);
              isOverflow = (clothesCount > MAX_TOTAL_CAPACITY);
              preferences.putInt("clothes", clothesCount);
              preferences.putBool("ovf", isOverflow);
              xSemaphoreGive(stateMutex);
            }
            updateLEDStatus(clothesCount, isOverflow);
          }
        }
      }
      http.end();
    }
    vTaskDelay(pdMS_TO_TICKS(15));
  }
}

void setup() {
  Serial.begin(115200);
  delay(300);

  preferences.begin("sf-inventory", false);
  stateMutex = xSemaphoreCreateMutex();

  pinMode(LED_RAK_A, OUTPUT);
  pinMode(LED_RAK_B, OUTPUT);
  pinMode(LED_RAK_C, OUTPUT);

  // Otomatis bersihkan memori lama saat upload versi v16 ini
  if (!preferences.getBool("clean_v19", false)) {
    jalankanResetTotalESP32();
  } else {
    clothesCount = constrain(preferences.getInt("clothes", 0), 0, MAX_TOTAL_CAPACITY);
    isOverflow = preferences.getBool("ovf", false);
    updateLEDStatus(clothesCount, isOverflow);
  }

  pinMode(PIN_ENA, OUTPUT);
  pinMode(PIN_IN1, OUTPUT);
  pinMode(PIN_IN2, OUTPUT);
  pinMode(PIN_IR, INPUT_PULLDOWN);
  pinMode(PIN_ENCODER, INPUT);

  irLastState = digitalRead(PIN_IR);
  attachInterrupt(digitalPinToInterrupt(PIN_ENCODER), encoderISR, RISING);

  ledcAttach(PIN_ENA, 5000, 8);
  ledcWrite(PIN_ENA, motorPWM);
  digitalWrite(PIN_IN1, HIGH);
  digitalWrite(PIN_IN2, LOW);

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.setSleep(false);
  WiFi.begin(ssid, password);

  unsigned long wStart = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - wStart < 15000) {
    delay(300);
    Serial.print(".");
  }
  Serial.println("\n[SYSTEM] Siap! Sensor GPIO 32 (Active HIGH) & LED v16 aktif.");

  xTaskCreatePinnedToCore(taskKirimLaravel, "TaskKirim", 8192, NULL, 2, NULL, 0);
  lastRPMCalcTime = millis();
}

void loop() {
  unsigned long now = millis();

  if (Serial.available() > 0) {
    String cmd = Serial.readStringUntil('\n');
    cmd.trim();
    cmd.toUpperCase();
    if (cmd == "RESET") jalankanResetTotalESP32();
  }

  bool irNow = digitalRead(PIN_IR);
  if (irNow == IR_ACTIVE_STATE && irLastState != IR_ACTIVE_STATE && (now - lastIRTriggerTime >= IR_DEBOUNCE)) {
    lastIRTriggerTime = now;

    if (clothesCount >= MAX_TOTAL_CAPACITY) {
      if (!isOverflow) {
        if (xSemaphoreTake(stateMutex, portMAX_DELAY) == pdTRUE) {
          isOverflow = true;
          preferences.putBool("ovf", true);
          xSemaphoreGive(stateMutex);
        }
        updateLEDStatus(clothesCount, true);
      }
      Serial.println("[OVERFLOW] Melewati kapasitas 15 per rak! LED BERKEDIP.");
    } else {
      int nextCount = clothesCount + 1;
      int slotNow = ((nextCount - 1) % MAX_CAPACITY) + 1;
      String rakNow = getKodeRak(nextCount);
      double rpmSend = currentRPM > 0 ? currentRPM : targetRPM;

      tambahAntrean(rpmSend, nextCount, slotNow, rakNow);

      if (xSemaphoreTake(stateMutex, portMAX_DELAY) == pdTRUE) {
        clothesCount = nextCount;
        preferences.putInt("clothes", clothesCount);
        xSemaphoreGive(stateMutex);
      }
      Serial.printf("[SENSOR] Item #%d masuk %s (Slot %d/%d)\n",
        clothesCount, rakNow.c_str(), slotNow, MAX_CAPACITY);
      updateLEDStatus(clothesCount, false);
    }
  }
  irLastState = irNow;
  updateLEDBlink(now, isOverflow);

  if (now - lastRPMCalcTime >= 200) {
    noInterrupts();
    unsigned long pulses = encoderPulseCount;
    encoderPulseCount = 0;
    interrupts();

    rawRPM = (pulses / 20.0) * 300.0;
    currentRPM = (0.7 * rawRPM) + (0.3 * currentRPM);

    errorNow = targetRPM - currentRPM;
    integralSum = constrain(integralSum + (errorNow * deltaT), -255.0, 255.0);
    derivativeErr = (errorNow - errorPrev) / deltaT;
    errorPrev = errorNow;

    double u_k = (Kp * errorNow) + (Ki * integralSum) + (Kd * derivativeErr);
    motorPWM = constrain((int)u_k, 80, 255);
    ledcWrite(PIN_ENA, motorPWM);
    lastRPMCalcTime = now;
  }
}
