#include <Arduino.h>
#include <WiFiManager.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <ESP32Servo.h>
#include "RTClib.h"
#include <Preferences.h>
#include <time.h>

const char* mqtt_server = "thingsboard.cloud";
#define TOKEN "gVP7NY8XIOOqHuiPHRsQ" // <-- TOKEN THINGSBOARD CỦA BẠN
#define ATTRIBUTE_TOPIC "v1/devices/me/attributes"
#define TELEMETRY_TOPIC "v1/devices/me/telemetry"

WiFiClient espClient;
PubSubClient client(espClient);

LiquidCrystal_I2C lcd(0x27, 16, 2);
RTC_DS3231 rtc;
Servo servos[4];
Preferences prefs;

const int servoPins[4] = {19, 26, 27, 23};
const int RESET_PIN = 14;        
const int BUZZER_PIN = 18;
const int NOTIFY_LED_PIN = 2;   

// --- CẤU TRÚC DỮ LIỆU ---
struct AlarmConfig {
  int hour;
  int minute;
  bool active;
  bool acknowledged; 
  bool isTriggered;          // Đang trong trạng thái báo động (reo còi, mở nắp)
  unsigned long triggerTime; // Thời điểm bắt đầu báo động (millis)
  bool historyPending;       // Gửi telemetry log báo đã uống thuốc
  bool historyMissed;        // Gửi telemetry log báo bỏ lỡ cữ thuốc
  uint32_t lastAckedDay;     // Lưu ngày đã uống dạng Epoch Day (số ngày từ 1970)
  bool isSnoozed;            // Trạng thái đang báo lại (snoozed)
  unsigned long snoozeTime;  // Thời điểm bắt đầu báo lại (millis)
  bool preAlarmSent;         // Đã gửi thông báo trước 5 phút
  int dailyStatus;           // 0: Chưa uống, 1: Đã uống, 2: Bỏ lỡ
} alarms[4];

bool manualState[4] = {false, false, false, false}; 
bool servoOpened[4] = {false, false, false, false}; 
unsigned long openTime[4] = {0, 0, 0, 0};           

// --- FREERTOS HANDLES ---
TaskHandle_t TaskAlarmHandle;
TaskHandle_t TaskLCDHandle;
TaskHandle_t TaskCloudHandle;

SemaphoreHandle_t i2cMutex;
struct MqttMsg {
  char topic[64];
  char payload[128];
};
QueueHandle_t mqttQueue;

volatile bool isSystemAlarming = false;
volatile bool refillMode = false;       // Trạng thái mở tất cả các ngăn

// --- KHAI BÁO NGUYÊN MẪU HÀM ---
DateTime getRTCNow();
void saveAlarmConfig(int i, int h, int m);
void saveAlarmLastAckedDay(int i, uint32_t epochDay);
void saveAlarmDailyStatus(int i, int status);
void sendMqttQueue(const char* topic, const char* payload);
void handleAcknowledgeAll(const DateTime& now);
void handleSnoozeAll();

void moveServo(int idx, bool openState) {
  int angle = openState ? 90 : 0;
  servos[idx].write(angle);
  Serial.printf("SERVO %d -> %d\n", idx, angle);
  vTaskDelay(pdMS_TO_TICKS(100)); // Tránh sụt áp khi kích hoạt nhiều servo, không block luồng FreeRTOS
}
void syncRTCFromNTP();

// --- HÀM ĐỌC RTC AN TOÀN ---
DateTime getRTCNow() {
  static DateTime lastValidTime(2026, 1, 1, 0, 0, 0);
  if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
    lastValidTime = rtc.now();
    xSemaphoreGive(i2cMutex);
  }
  return lastValidTime;
}

// --- HÀM LƯU PREFERENCES AN TOÀN ---
void saveAlarmConfig(int i, int h, int m) {
  if (prefs.begin("pillbox", false)) {
    char keyH[5], keyM[5];
    snprintf(keyH, sizeof(keyH), "h%d", i);
    snprintf(keyM, sizeof(keyM), "m%d", i);
    prefs.putInt(keyH, h);
    prefs.putInt(keyM, m);
    prefs.end();
  }
}

void saveAlarmLastAckedDay(int i, uint32_t epochDay) {
  if (prefs.begin("pillbox", false)) {
    char keyD[5];
    snprintf(keyD, sizeof(keyD), "d%d", i);
    prefs.putUInt(keyD, epochDay);
    prefs.end();
  }
}

void saveAlarmDailyStatus(int i, int status) {
  if (prefs.begin("pillbox", false)) {
    char keyS[5];
    snprintf(keyS, sizeof(keyS), "s%d", i);
    prefs.putInt(keyS, status);
    prefs.end();
  }
}

// ===== DONG BO GIO INTERNET -> RTC =====
void syncRTCFromNTP() {

  if (WiFi.status() != WL_CONNECTED)
      return;

  Serial.println("Dang dong bo gio...");

  configTime(
      7 * 3600,
      0,
      "pool.ntp.org",
      "time.nist.gov"
  );

  struct tm timeinfo;

  if (getLocalTime(&timeinfo, 10000)) {

      if (
          xSemaphoreTake(
              i2cMutex,
              pdMS_TO_TICKS(500)
          ) == pdTRUE
      ) {

          rtc.adjust(
              DateTime(
                  timeinfo.tm_year + 1900,
                  timeinfo.tm_mon + 1,
                  timeinfo.tm_mday,
                  timeinfo.tm_hour,
                  timeinfo.tm_min,
                  timeinfo.tm_sec
              )
          );

          xSemaphoreGive(i2cMutex);
      }

      Serial.println("RTC CAP NHAT OK");

  } else {

      Serial.println("LOI DONG BO GIO");
  }
}

// --- HÀM ĐẨY MESSAGE VÀO QUEUE ---
void sendMqttQueue(const char* topic, const char* payload) {
  MqttMsg msg;
  strncpy(msg.topic, topic, sizeof(msg.topic) - 1);
  msg.topic[sizeof(msg.topic) - 1] = '\0';
  strncpy(msg.payload, payload, sizeof(msg.payload) - 1);
  msg.payload[sizeof(msg.payload) - 1] = '\0';
  xQueueSend(mqttQueue, &msg, (TickType_t)0);
}

// --- XỬ LÝ XÁC NHẬN ĐÃ UỐNG THUỐC ---
void handleAcknowledgeAll(const DateTime& now) {
  uint32_t epochDay = now.unixtime() / 86400;
  for (int i = 0; i < 4; i++) {
    manualState[i] = false;

    if (alarms[i].isTriggered || alarms[i].isSnoozed) {
      alarms[i].isTriggered = false;
      alarms[i].isSnoozed = false;
      alarms[i].acknowledged = true;
      alarms[i].preAlarmSent = false;
      alarms[i].dailyStatus = 1; // Đã uống
      alarms[i].lastAckedDay = epochDay;
      saveAlarmLastAckedDay(i, epochDay);
      saveAlarmDailyStatus(i, 1);

      alarms[i].historyPending = true; // Kích hoạt gửi telemetry lịch sử uống thuốc
      
      Serial.printf("[XAC NHAN] Da uong thuoc Ngan %d\n", i + 1);
    }

    // Đồng bộ nút bấm trên giao diện Web về trạng thái TẮT (OFF)
    char payload[64];
    snprintf(payload, sizeof(payload), "{\"state_ngan%d\": false}", i + 1);
    sendMqttQueue(ATTRIBUTE_TOPIC, payload);
  }
}

// --- XỬ LÝ BÁO LẠI (SNOOZE) ---
void handleSnoozeAll() {
  bool snoozedAny = false;
  for (int i = 0; i < 4; i++) {
    if (alarms[i].isTriggered) {
      alarms[i].isTriggered = false;
      alarms[i].isSnoozed = true;
      alarms[i].snoozeTime = millis();
      snoozedAny = true;
      
      manualState[i] = false;
      
      Serial.printf("[BAO LAI] Da tam hoan Ngan %d trong 5 phut\n", i + 1);

      char payload[64];
      snprintf(payload, sizeof(payload), "{\"state_ngan%d\": false}", i + 1);
      sendMqttQueue(ATTRIBUTE_TOPIC, payload);
    }
  }
  if (snoozedAny) {
    // Bíp ngắn báo hiệu đã Snooze thành công
    digitalWrite(BUZZER_PIN, HIGH);
    vTaskDelay(pdMS_TO_TICKS(150));
    digitalWrite(BUZZER_PIN, LOW);
  }
}

// --- CALLBACK MQTT ---
void mqttCallback(char* topic, byte* payload, unsigned int length) {
  String topicStr = String(topic);
  JsonDocument doc; 
  DeserializationError error = deserializeJson(doc, payload, length);
  if (error) return;

  if (topicStr.startsWith("v1/devices/me/rpc/request/")) {
    String requestId = topicStr.substring(26); 
    String method = doc["method"].as<String>();
    
    // HỖ TRỢ RPC: ackAlarm hoặc ackAll (Xác nhận tắt báo thức từ xa)
    if (method == "ackAlarm" || method == "ackAll") {
      DateTime now = getRTCNow();
      handleAcknowledgeAll(now);
      
      String responseTopic = "v1/devices/me/rpc/response/" + requestId;
      client.publish(responseTopic.c_str(), "true");
      return;
    }

    // Chặn mở thủ công khi đang báo động
    if (isSystemAlarming) {
      String responseTopic = "v1/devices/me/rpc/response/" + requestId;
      client.publish(responseTopic.c_str(), "false");
      return; 
    }

    bool isTurnedOn = doc["params"].as<bool>();
    int targetNgan = -1;
    if (method == "setNgan1") targetNgan = 0;
    else if (method == "setNgan2") targetNgan = 1;
    else if (method == "setNgan3") targetNgan = 2;
    else if (method == "setNgan4") targetNgan = 3;

    if (targetNgan != -1) {
      // Chỉ thay đổi trạng thái mong muốn, điều khiển servo thực tế sẽ do TaskAlarm xử lý
      manualState[targetNgan] = isTurnedOn;
      if (isTurnedOn) {
        openTime[targetNgan] = millis();
      }
      
      Serial.printf("[MO THU CONG] Da %s Ngan %d\n", isTurnedOn ? "mo" : "dong", targetNgan + 1);

      String responseTopic = "v1/devices/me/rpc/response/" + requestId;
      client.publish(responseTopic.c_str(), isTurnedOn ? "true" : "false");

      char payloadTele[64];
      snprintf(payloadTele, sizeof(payloadTele), "{\"state_ngan%d\": %s}", targetNgan + 1, isTurnedOn ? "true" : "false");
      sendMqttQueue(ATTRIBUTE_TOPIC, payloadTele); 
    }
    return; 
  }

  if (topicStr == ATTRIBUTE_TOPIC) {
    for (int i = 0; i < 4; i++) {
      char keyH[5], keyM[5];
      snprintf(keyH, sizeof(keyH), "h%d", i);
      snprintf(keyM, sizeof(keyM), "m%d", i);

      bool isUpdated = false;
      // Dùng !doc[key].isNull() để tương thích tốt cả dạng Số và dạng Chuỗi nhận từ ThingsBoard
      if (!doc[keyH].isNull()) { 
        alarms[i].hour = doc[keyH].as<int>(); 
        isUpdated = true; 
      }
      if (!doc[keyM].isNull()) { 
        alarms[i].minute = doc[keyM].as<int>(); 
        isUpdated = true; 
      }

      if (isUpdated) {
        alarms[i].active = true;
        alarms[i].acknowledged = false;
        alarms[i].isTriggered = false;
        alarms[i].isSnoozed = false;
        alarms[i].preAlarmSent = false;
        alarms[i].dailyStatus = 0;
        alarms[i].lastAckedDay = 0;
        saveAlarmConfig(i, alarms[i].hour, alarms[i].minute);
        saveAlarmLastAckedDay(i, 0);
        saveAlarmDailyStatus(i, 0);
        
        Serial.printf("[HEN GIO] Da hen gio Ngan %d luc %02d:%02d\n", i + 1, alarms[i].hour, alarms[i].minute);
      }
    }
  }
}

// --- TASK ĐIỀU KHIỂN & BÁO THỨC ---
void TaskAlarm(void *pvParameters) {
  unsigned long lastBlinkTime = 0;
  bool blinkState = false;
  
  static unsigned long lastClickTime = 0; 
  static int clickCount = 0;
  static bool waitingForClickWindow = false;
  static unsigned long pressStartTime = 0;
  static bool isHolding = false;

  for (;;) {
    DateTime now = getRTCNow();
    bool anyAlarmActive = false;
    uint32_t currentEpochDay = now.unixtime() / 86400;

    // 1. NÚT NHẤN ĐA NĂNG (POLLING CHỐNG DỘI NHẠY CAO)
    bool btnState = (digitalRead(RESET_PIN) == LOW);
    
    if (btnState) {
      if (!isHolding) {
        isHolding = true;
        pressStartTime = millis();
      }
    } else {
      if (isHolding) {
        isHolding = false;
        unsigned long pressDuration = millis() - pressStartTime;
        if (pressDuration >= 50) { // Bộ lọc nhiễu 50ms
          clickCount++;
          lastClickTime = millis();
          waitingForClickWindow = true;
        }
      }
    }

    // Xử lý đếm click trong cửa sổ 400ms
    if (waitingForClickWindow && (millis() - lastClickTime > 400)) {
      waitingForClickWindow = false;
      
      if (refillMode) {
        // Đang ở chế độ nạp thuốc
        if (clickCount >= 2) {
          refillMode = false;
          // Bíp báo hiệu thoát
          digitalWrite(BUZZER_PIN, HIGH);
          vTaskDelay(pdMS_TO_TICKS(150));
          digitalWrite(BUZZER_PIN, LOW);
          
          Serial.println("[NAP THUOC] Da hoan tat nap thuoc. Dong tat ca cac ngan.");
          for (int i = 0; i < 4; i++) {
            manualState[i] = false;
            char payloadTele[64];
            snprintf(payloadTele, sizeof(payloadTele), "{\"state_ngan%d\": false}", i + 1);
            sendMqttQueue(ATTRIBUTE_TOPIC, payloadTele);
          }
        }
      } else {
        // Chế độ bình thường
        bool hasActiveAlarm = false;
        for (int i = 0; i < 4; i++) {
          if (alarms[i].isTriggered || alarms[i].isSnoozed) {
            hasActiveAlarm = true;
            break;
          }
        }

        if (hasActiveAlarm) {
          // Đang có báo động -> Nhấp 1 lần = Xác nhận đã uống thuốc
          if (clickCount >= 1) {
            handleAcknowledgeAll(now);
          }
        } else {
          // Không có báo động -> Nhấp đúp = Vào chế độ nạp thuốc (Mở tất cả)
          if (clickCount >= 2) {
            refillMode = true;
            digitalWrite(BUZZER_PIN, HIGH);
            vTaskDelay(pdMS_TO_TICKS(150));
            digitalWrite(BUZZER_PIN, LOW);
            
            Serial.println("[NAP THUOC] Vao che do nap thuoc (Double Click). Mo tat ca cac ngan.");
            for (int i = 0; i < 4; i++) {
              manualState[i] = true;
              openTime[i] = millis();
            }
          }
        }
      }
      clickCount = 0;
    }

    // 2. LOGIC BÁO THỨC & ĐÓNG MỞ SERVO
    for (int i = 0; i < 4; i++) {
      if (alarms[i].active) {
        // Kích hoạt báo thức khi đến giờ (nếu chưa uống, không đang báo động/báo lại, và chưa uống hôm nay)
        if (now.hour() == alarms[i].hour && now.minute() == alarms[i].minute && 
            !alarms[i].acknowledged && !alarms[i].isTriggered && !alarms[i].isSnoozed &&
            currentEpochDay != alarms[i].lastAckedDay) {
          
          alarms[i].isTriggered = true;
          alarms[i].triggerTime = millis();
          Serial.printf("[BAO THUC] Den gio uong thuoc Ngan %d!\n", i + 1);
        }

        // Nhắc nhở trước 5 phút
        int preH = alarms[i].hour;
        int preM = alarms[i].minute - 5;
        if (preM < 0) {
          preM += 60;
          preH -= 1;
          if (preH < 0) preH = 23;
        }

        if (now.hour() == preH && now.minute() == preM && 
            !alarms[i].acknowledged && !alarms[i].preAlarmSent && 
            currentEpochDay != alarms[i].lastAckedDay) {
          
          alarms[i].preAlarmSent = true;
          char payload[128];
          snprintf(payload, sizeof(payload), "{\"log_ngan%d\":\"Upcoming (in 5 mins)\"}", i + 1);
          sendMqttQueue(TELEMETRY_TOPIC, payload);
          Serial.printf("[NHAC NHO] Sap toi gio uong thuoc Ngan %d (5 phut nua)\n", i + 1);
        }
        
        // Reset trạng thái khi qua ngày mới
        if (currentEpochDay != alarms[i].lastAckedDay && alarms[i].lastAckedDay != 0) {
          alarms[i].acknowledged = false; 
          alarms[i].preAlarmSent = false;
          if (!alarms[i].isTriggered) {
             alarms[i].dailyStatus = 0;
             saveAlarmDailyStatus(i, 0);
          }
        }
      }

      // Xử lý Snooze re-trigger sau 5 phút (300000ms)
      if (alarms[i].isSnoozed && (millis() - alarms[i].snoozeTime > 300000)) {
        alarms[i].isSnoozed = false;
        alarms[i].isTriggered = true;
        alarms[i].triggerTime = millis(); // Reset thời gian báo động để tính lại 10 phút timeout
        Serial.printf("[BAO THUC] Den gio uong thuoc Ngan %d! (Bao lai)\n", i + 1);
      }

      // Xử lý Timeout báo thức sau 1 phút (60000ms) - TEST MODE
      if (alarms[i].isTriggered && (millis() - alarms[i].triggerTime > 60000)) {
        alarms[i].isTriggered = false;
        alarms[i].acknowledged = true; 
        alarms[i].preAlarmSent = false;
        alarms[i].dailyStatus = 2; // Bỏ lỡ
        alarms[i].lastAckedDay = currentEpochDay;
        saveAlarmLastAckedDay(i, currentEpochDay);
        saveAlarmDailyStatus(i, 2);
        alarms[i].historyMissed = true; // Gửi cảnh báo bỏ lỡ
        Serial.printf("[BO LO] Da bo lo cu thuoc Ngan %d luc %02d:%02d\n", i + 1, alarms[i].hour, alarms[i].minute);
      }

      // Xử lý tự động đóng nắp mở thủ công sau 1 phút (60000ms) - TEST MODE
      if (manualState[i] && !refillMode && (millis() - openTime[i] > 60000)) {
        manualState[i] = false;
        char payload[64];
        snprintf(payload, sizeof(payload), "{\"state_ngan%d\": false}", i + 1);
        sendMqttQueue(ATTRIBUTE_TOPIC, payload);
      }

      // ĐIỀU KHIỂN SERVO TẬP TRUNG TẠI ĐÂY (TRÁNH XUNG ĐỘT LUỒNG GIỮA CÁC CORE)
      bool shouldBeOpen = alarms[i].isTriggered || manualState[i];

      if (shouldBeOpen != servoOpened[i]) {
        servoOpened[i] = shouldBeOpen;
        moveServo(i, shouldBeOpen);
      }
            
      if (alarms[i].isTriggered) {
        anyAlarmActive = true;
      }
    }

    isSystemAlarming = anyAlarmActive;

    // 2.5 BÁO CÁO HÀNG NGÀY LÚC 20H
    static uint32_t lastDigestDay = 0;
    if (now.hour() == 20 && currentEpochDay != lastDigestDay) {
      lastDigestDay = currentEpochDay;
      char summary[256] = "";
      bool hasActive = false;
      for (int i = 0; i < 4; i++) {
        if (alarms[i].active) {
          hasActive = true;
          char st[32];
          if (alarms[i].dailyStatus == 1) strcpy(st, "Đã uống");
          else if (alarms[i].dailyStatus == 2) strcpy(st, "Bỏ lỡ");
          else strcpy(st, "Chưa uống");
          
          char line[64];
          snprintf(line, sizeof(line), "- Ngăn %d: %s\\n", i + 1, st);
          strcat(summary, line);
        }
      }
      if (hasActive) {
        char payload[384];
        snprintf(payload, sizeof(payload), "{\"daily_digest\":\"%s\"}", summary);
        sendMqttQueue(TELEMETRY_TOPIC, payload);
        Serial.println("[BAO CAO] Da gui bao cao uong thuoc luc 20h");
      }
    }

    // 3. ĐÈN VÀ CÒI BÁO ĐỘNG
    if (isSystemAlarming) {
      if (millis() - lastBlinkTime >= 500) {
        lastBlinkTime = millis();
        blinkState = !blinkState;
        digitalWrite(BUZZER_PIN, blinkState ? HIGH : LOW);
        digitalWrite(NOTIFY_LED_PIN, blinkState ? HIGH : LOW);
      }
    } else {
      digitalWrite(BUZZER_PIN, LOW);
      digitalWrite(NOTIFY_LED_PIN, LOW);
      blinkState = false;
    }
    
    vTaskDelay(pdMS_TO_TICKS(50));
  }
}

// --- TASK HIỂN THỊ LCD ---
void TaskDisplay(void *pvParameters) {
  int lastSecond = -1; 
  char dateBuf[24], timeBuf[24]; 

  for (;;) {
    DateTime now = getRTCNow();
    
    if (refillMode) {
      if (now.second() != lastSecond) {
        lastSecond = now.second();
        if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
          lcd.setCursor(0, 0); lcd.print("CHEDO: NAP THUOC");
          lcd.setCursor(0, 1); lcd.print("BAM DUP DE DONG ");
          xSemaphoreGive(i2cMutex);
        }
      }
    } else if (isSystemAlarming) {
      if (now.second() != lastSecond) { 
        lastSecond = now.second();
        
        int trigHour = now.hour();
        int trigMinute = now.minute();
        char openNganBuf[17] = "";
        
        for (int i = 0; i < 4; i++) {
          if (alarms[i].isTriggered) {
            trigHour = alarms[i].hour;
            trigMinute = alarms[i].minute;
            
            char temp[4];
            snprintf(temp, sizeof(temp), "%d ", i + 1);
            strcat(openNganBuf, temp);
          }
        }
        
        char line1[17];
        char line2[17];
        snprintf(line1, sizeof(line1), "HEN GIO: %02d:%02d  ", trigHour, trigMinute);
        snprintf(line2, sizeof(line2), "MO NGAN: %-7s", openNganBuf);
        
        if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
          lcd.setCursor(0, 0); lcd.print(line1); 
          lcd.setCursor(0, 1); lcd.print(line2);
          xSemaphoreGive(i2cMutex);
        }
      }
    } else {
      // Kiểm tra xem có ngăn nào mở thủ công không
      bool anyManualOpen = false;
      char manualNganBuf[17] = "";
      for (int i = 0; i < 4; i++) {
        if (manualState[i]) {
          anyManualOpen = true;
          char temp[4];
          snprintf(temp, sizeof(temp), "%d ", i + 1);
          strcat(manualNganBuf, temp);
        }
      }

      if (anyManualOpen) {
        if (now.second() != lastSecond) {
          lastSecond = now.second();
          char line2[17];
          snprintf(line2, sizeof(line2), "Ngan: %-10s", manualNganBuf);
          if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
            lcd.setCursor(0, 0); lcd.print("MO THU CONG     ");
            lcd.setCursor(0, 1); lcd.print(line2);
            xSemaphoreGive(i2cMutex);
          }
        }
      } else {
        if (now.second() != lastSecond) {
          lastSecond = now.second();
          snprintf(dateBuf, sizeof(dateBuf), "Date:%02d/%02d/%04d    ", now.day(), now.month(), now.year());
          snprintf(timeBuf, sizeof(timeBuf), "Time:%02d:%02d:%02d    ", now.hour(), now.minute(), now.second());
          
          if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
            lcd.setCursor(0, 0); lcd.print(dateBuf);
            lcd.setCursor(0, 1); lcd.print(timeBuf);
            xSemaphoreGive(i2cMutex);
          }
        }
      }
    }
    vTaskDelay(pdMS_TO_TICKS(100)); 
  }
}

// --- TASK MẠNG & CLOUD ---
void TaskCloud(void *pvParameters) {
  bool firstConnect = true;

  Serial.println("Đang kiểm tra kết nối WiFi...");
  
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false); // Tắt chế độ ngủ của WiFi để tránh rớt mạng

  // 1. Thử kết nối mạng đã lưu trên chip
  if (WiFi.status() != WL_CONNECTED) {
    WiFi.begin();
    unsigned long startAttemptTime = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - startAttemptTime < 6000) {
      vTaskDelay(pdMS_TO_TICKS(500));
      Serial.print(".");
    }
  }

  // 3. Nếu vẫn không kết nối được, mở WiFiManager AP Portal để cấu hình thủ công
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("\nKhông kết nối được WiFi. Mở cổng cấu hình WiFiManager...");
    WiFiManager wm;
    wm.setConnectTimeout(5);
    wm.setConfigPortalTimeout(180);
    if (!wm.autoConnect("Smart_Pillbox")) {
      Serial.println("Không thể kết nối WiFi, Khởi động lại hệ thống...");
      vTaskDelay(pdMS_TO_TICKS(3000));
      ESP.restart();
    }
  }
  
  Serial.println("\nWiFi Đã Kết Nối!");
  syncRTCFromNTP();
  
  client.setServer(mqtt_server, 1883);
  client.setCallback(mqttCallback);
  client.setBufferSize(512); 

  for (;;) {
    if (WiFi.status() == WL_CONNECTED) {
      if (!client.connected()) {
        if (client.connect("SmartPillbox_ESP32", TOKEN, NULL)) {
          client.subscribe(ATTRIBUTE_TOPIC); 
          client.subscribe("v1/devices/me/rpc/request/+"); 
          
          if (firstConnect) {
            firstConnect = false;
            for (int i = 0; i < 4; i++) {
              char payload[64];
              snprintf(payload, sizeof(payload), "{\"state_ngan%d\":false}", i + 1);
              client.publish(ATTRIBUTE_TOPIC, payload);
            }
          }
        } else {
          vTaskDelay(pdMS_TO_TICKS(5000));
        }
      } else {
        client.loop(); 
        
        // Gửi MQTT từ Queue an toàn
        MqttMsg outMsg;
        if (xQueueReceive(mqttQueue, &outMsg, 0) == pdTRUE) {
          client.publish(outMsg.topic, outMsg.payload);
        }

        // Gửi lịch sử uống thuốc (chỉ xóa cờ khi gửi thành công)
        DateTime now = getRTCNow();
        for (int i = 0; i < 4; i++) {
          if (alarms[i].historyPending) {
            char payload[128];
            snprintf(payload, sizeof(payload), "{\"log_ngan%d\":\"Taken (%02d:%02d)\"}", i + 1, now.hour(), now.minute());
            if (client.publish(TELEMETRY_TOPIC, payload)) {
              alarms[i].historyPending = false;
            }
          }
          if (alarms[i].historyMissed) {
            char payload[128];
            snprintf(payload, sizeof(payload), "{\"log_ngan%d\":\"Missed (%02d:%02d)\"}", i + 1, alarms[i].hour, alarms[i].minute);
            if (client.publish(TELEMETRY_TOPIC, payload)) {
              alarms[i].historyMissed = false;
            }
          }
        }
      }
    } else {
      // Mất kết nối WiFi, thử kết nối lại
      Serial.println("Mat ket noi WiFi, dang thu ket noi lai...");
      WiFi.reconnect();
      vTaskDelay(pdMS_TO_TICKS(5000));
    }
    vTaskDelay(pdMS_TO_TICKS(50));
  }
}

void setup() {
  Serial.begin(115200);
  Wire.begin(21, 22);

  i2cMutex = xSemaphoreCreateMutex();
  mqttQueue = xQueueCreate(30, sizeof(MqttMsg));
  
  if (!rtc.begin()) {
    Serial.println("Khong tim thay RTC!");
  } else {
    if (rtc.lostPower()) {
      rtc.adjust(DateTime(F(__DATE__), F(__TIME__)));
    }
  }

  lcd.init();
  lcd.backlight();

  pinMode(RESET_PIN, INPUT_PULLUP);
  pinMode(NOTIFY_LED_PIN, OUTPUT);
  pinMode(BUZZER_PIN, OUTPUT);
  // Khởi tạo và khôi phục trạng thái từ Preferences
  DateTime now = rtc.now();
  uint32_t currentEpochDay = now.unixtime() / 86400;
  
  if (prefs.begin("pillbox", false)) {
    for (int i = 0; i < 4; i++) {
      char keyH[5], keyM[5], keyD[5], keyS[5];
      snprintf(keyH, sizeof(keyH), "h%d", i);
      snprintf(keyM, sizeof(keyM), "m%d", i);
      snprintf(keyD, sizeof(keyD), "d%d", i);
      snprintf(keyS, sizeof(keyS), "s%d", i);

      alarms[i].hour = prefs.getInt(keyH, -1);
      alarms[i].minute = prefs.getInt(keyM, -1);
      alarms[i].active = (alarms[i].hour != -1);
      alarms[i].lastAckedDay = prefs.getUInt(keyD, 0);
      alarms[i].dailyStatus = prefs.getInt(keyS, 0);
      
      alarms[i].isTriggered = false;
      alarms[i].isSnoozed = false;
      alarms[i].historyPending = false;
      alarms[i].historyMissed = false;
      alarms[i].preAlarmSent = false;
      
      // Khôi phục trạng thái đã uống hôm nay nếu đã lưu
      if (alarms[i].active && alarms[i].lastAckedDay == currentEpochDay) {
        alarms[i].acknowledged = true;
      } else {
        alarms[i].acknowledged = false;
      }
    }
    prefs.end();
  }

  // Khởi tạo servo góc 0 độ
  for (int i = 0; i < 4; i++) {
    servos[i].setPeriodHertz(50);
    servos[i].attach(servoPins[i]);
    servos[i].write(0);
    vTaskDelay(pdMS_TO_TICKS(150)); // Tránh sụt áp khởi động
    servoOpened[i] = false;
  }

  xTaskCreatePinnedToCore(TaskAlarm, "AlarmTask", 4096, NULL, 3, &TaskAlarmHandle, 1);
  xTaskCreatePinnedToCore(TaskDisplay, "LCDTask", 2048, NULL, 1, &TaskLCDHandle, 0);
  xTaskCreatePinnedToCore(TaskCloud, "CloudTask", 4096, NULL, 1, &TaskCloudHandle, 0);
}

void loop() { 
  vTaskDelete(NULL); 
}