#include <Arduino.h>
#include <WiFiManager.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <ESP32Servo.h>
#include "RTClib.h"
#include <Preferences.h>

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
  bool historyPending;
  uint8_t lastAckedDay; 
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
volatile bool resetRequested = false; 
portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;

// --- HÀM ĐỌC RTC AN TOÀN ---
DateTime getRTCNow() {
  DateTime now;
  if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
    now = rtc.now();
    xSemaphoreGive(i2cMutex);
  }
  return now;
}

// --- NGẮT NÚT NHẤN ---
void IRAM_ATTR resetISR() {
  portENTER_CRITICAL_ISR(&mux);
  resetRequested = true;
  portEXIT_CRITICAL_ISR(&mux);
}

// --- HÀM ĐẨY MESSAGE VÀO QUEUE ---
void sendMqttQueue(const char* topic, const char* payload) {
  MqttMsg msg;
  strncpy(msg.topic, topic, sizeof(msg.topic) - 1);
  strncpy(msg.payload, payload, sizeof(msg.payload) - 1);
  xQueueSend(mqttQueue, &msg, (TickType_t)0);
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
    bool isTurnedOn = doc["params"].as<bool>();
    // HỖ TRỢ NÚT BẤM "TẮT BÁO THỨC TỔNG" TRÊN APP (RPC Method: ackAlarm hoặc ackAll)
if (method == "ackAlarm" || method == "ackAll") {
  DateTime now = getRTCNow();
  for (int i = 0; i < 4; i++) {
    servos[i].write(0);         // 1. Đóng tất cả nắp ngăn thuốc ngay lập tức
    servoOpened[i] = false;     // 2. Reset cờ trạng thái servo
    manualState[i] = false;     // 3. Xoá trạng thái mở thủ công

    // 4. Nếu ngăn nào đang tới giờ báo thức thì xác nhận ĐÃ UỐNG THUỐC
    if (alarms[i].active && now.hour() == alarms[i].hour && now.minute() == alarms[i].minute) {
      if (!alarms[i].acknowledged) {
        alarms[i].acknowledged = true;
        alarms[i].lastAckedDay = now.day(); // Ghi nhớ ngày hôm nay đã uống
        alarms[i].historyPending = true;    // Gửi lịch sử lên Telemetry
      }
    }
    // 5. Đồng bộ tất cả công tắc (Switch) trên giao diện Web về trạng thái TẮT (OFF)
    char payloadTele[50];
    sprintf(payloadTele, "{\"state_ngan%d\": false}", i + 1);
    sendMqttQueue(ATTRIBUTE_TOPIC, payloadTele);
  }
  // Phản hồi lại ThingsBoard để nút bấm trên giao diện báo thành công (không bị xoay vòng báo Timeout)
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

    int targetNgan = -1;
    if (method == "setNgan1") targetNgan = 0;
    else if (method == "setNgan2") targetNgan = 1;
    else if (method == "setNgan3") targetNgan = 2;
    else if (method == "setNgan4") targetNgan = 3;

    if (targetNgan != -1) {
      manualState[targetNgan] = isTurnedOn;
      
      if (isTurnedOn) {
        servos[targetNgan].write(90);
        servoOpened[targetNgan] = true;
        openTime[targetNgan] = millis(); // Tính giờ 10s
      } else {
        servos[targetNgan].write(0);
        servoOpened[targetNgan] = false;
      }
      
      String responseTopic = "v1/devices/me/rpc/response/" + requestId;
      client.publish(responseTopic.c_str(), isTurnedOn ? "true" : "false");

      char payloadTele[50];
      sprintf(payloadTele, "{\"state_ngan%d\": %s}", targetNgan + 1, isTurnedOn ? "true" : "false");
      sendMqttQueue(ATTRIBUTE_TOPIC, payloadTele); 
    }
    return; 
  }

  if (topicStr == ATTRIBUTE_TOPIC) {
    for (int i = 0; i < 4; i++) {
      char keyH[5], keyM[5];
      sprintf(keyH, "h%d", i); sprintf(keyM, "m%d", i);

      bool isUpdated = false;
      if (doc.containsKey(keyH)) { alarms[i].hour = doc[keyH].as<int>(); isUpdated = true; }
      if (doc.containsKey(keyM)) { alarms[i].minute = doc[keyM].as<int>(); isUpdated = true; }

      if (isUpdated) {
        alarms[i].active = true;
        alarms[i].acknowledged = false;
        prefs.putInt(keyH, alarms[i].hour);
        prefs.putInt(keyM, alarms[i].minute);
      }
    }
  }
}

// --- TASK ĐIỀU KHIỂN & BÁO THỨC ---
void TaskAlarm(void *pvParameters) {
  unsigned long lastBlinkTime = 0;
  bool blinkState = false;
  static unsigned long lastPressTime = 0; 

  for (;;) {
    DateTime now = getRTCNow();
    bool anyAlarmActive = false;

    // 1. NÚT NHẤN TẮT BÁO THỨC (Debounce 300ms)
    if (resetRequested) {
      portENTER_CRITICAL(&mux);
      resetRequested = false;
      portEXIT_CRITICAL(&mux);

      if (millis() - lastPressTime > 300) { 
        lastPressTime = millis();
        
        for (int i = 0; i < 4; i++) {
          servos[i].write(0); 
          servoOpened[i] = false;

          if (alarms[i].active && now.hour() == alarms[i].hour && now.minute() == alarms[i].minute) {
            if (!alarms[i].acknowledged) {
              alarms[i].acknowledged = true;
              alarms[i].lastAckedDay = now.day(); 
              alarms[i].historyPending = true; 
            }
          }

          if (manualState[i]) {
            manualState[i] = false;
            char payload[50];
            sprintf(payload, "{\"state_ngan%d\": false}", i + 1);
            sendMqttQueue(ATTRIBUTE_TOPIC, payload);
          }
        }
      }
    }

    // 2. LOGIC BÁO THỨC & TỰ ĐÓNG SAU 10S
    for (int i = 0; i < 4; i++) {
      if (alarms[i].active && now.hour() == alarms[i].hour && now.minute() == alarms[i].minute) {
        if (!alarms[i].acknowledged) {
          anyAlarmActive = true;
          if (!servoOpened[i]) { 
            servos[i].write(90);
            servoOpened[i] = true;
          }
        }
      } else if (now.day() != alarms[i].lastAckedDay) { 
        alarms[i].acknowledged = false; 
      }

      if (manualState[i] && servoOpened[i] && (millis() - openTime[i] > 10000)) {
        manualState[i] = false;
        servoOpened[i] = false;
        servos[i].write(0);
        
        char payload[50];
        sprintf(payload, "{\"state_ngan%d\": false}", i + 1);
        sendMqttQueue(ATTRIBUTE_TOPIC, payload);
      }
    }

    isSystemAlarming = anyAlarmActive;

    // 3. ĐÈN VÀ CÒI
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

  for (;;) {
    DateTime now = getRTCNow();
    
    if (isSystemAlarming) {
      if (now.second() != lastSecond) { 
        lastSecond = now.second();
        lcd.setCursor(0, 0); lcd.print("!! DEN GIO !!   "); 
        lcd.setCursor(0, 1); lcd.print("!! UONG THUOC !!");
      }
    } else {
      if (now.second() != lastSecond) {
        lastSecond = now.second();
        char dateBuf[17], timeBuf[17];
        sprintf(dateBuf, "Date:%02d/%02d/%04d    ", now.day(), now.month(), now.year());
        sprintf(timeBuf, "Time:%02d:%02d:%02d    ", now.hour(), now.minute(), now.second());
        lcd.setCursor(0, 0); lcd.print(dateBuf);
        lcd.setCursor(0, 1); lcd.print(timeBuf);
      }
    }
    vTaskDelay(pdMS_TO_TICKS(100)); 
  }
}

// --- TASK MẠNG & CLOUD ---
void TaskCloud(void *pvParameters) {
  bool firstConnect = true;

  // CẤU HÌNH WIFIMANAGER
  WiFiManager wm;
  wm.setConnectTimeout(5);     // Thử bắt WiFi cũ trong 5 giây
  wm.setConfigPortalTimeout(180); // Mở portal cài mạng mới trong 3 phút

  Serial.println("Đang kiểm tra kết nối WiFi...");
  if (!wm.autoConnect("Smart_Pillbox")) {
    Serial.println("Không thể kết nối WiFi, Khởi động lại hệ thống...");
    vTaskDelay(pdMS_TO_TICKS(3000));
    ESP.restart(); // Reset nếu hết 3 phút không ai cài đặt
  }
  Serial.println("WiFi Đã Kết Nối!");
  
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
              char payload[50];
              sprintf(payload, "{\"state_ngan%d\":false}", i + 1);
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

        // Gửi lịch sử uống thuốc
        DateTime now = getRTCNow();
        for (int i = 0; i < 4; i++) {
          if (alarms[i].historyPending) {
            alarms[i].historyPending = false;
            char payload[100];
            sprintf(payload, "{\"log_ngan%d\":\"Đã uống (Lúc %02d:%02d)\"}", i + 1, now.hour(), now.minute());
            client.publish(TELEMETRY_TOPIC, payload);
          }
        }
      }
    }
    vTaskDelay(pdMS_TO_TICKS(50));
  }
}

void setup() {
  Serial.begin(115200);
  Wire.begin(21, 22);

  i2cMutex = xSemaphoreCreateMutex();
  mqttQueue = xQueueCreate(10, sizeof(MqttMsg));
  
  if (!rtc.begin()) Serial.println("Khong tim thay RTC!");
  if (rtc.lostPower()) rtc.adjust(DateTime(F(__DATE__), F(__TIME__)));

  lcd.init();
  lcd.backlight();

  pinMode(RESET_PIN, INPUT_PULLUP);
  pinMode(NOTIFY_LED_PIN, OUTPUT);
  pinMode(BUZZER_PIN, OUTPUT);
  attachInterrupt(digitalPinToInterrupt(RESET_PIN), resetISR, FALLING);

  for (int i = 0; i < 4; i++) {
    servos[i].attach(servoPins[i]);
    servos[i].write(0);
    alarms[i].acknowledged = false;
    alarms[i].historyPending = false;
    alarms[i].lastAckedDay = 0;
  }

  prefs.begin("pillbox", false);
  for (int i = 0; i < 4; i++) {
    char keyH[5], keyM[5];
    sprintf(keyH, "h%d", i); sprintf(keyM, "m%d", i);
    alarms[i].hour = prefs.getInt(keyH, -1);
    alarms[i].minute = prefs.getInt(keyM, -1);
    alarms[i].active = (alarms[i].hour != -1);
  }

  xTaskCreatePinnedToCore(TaskAlarm, "AlarmTask", 4096, NULL, 3, &TaskAlarmHandle, 1);
  xTaskCreatePinnedToCore(TaskDisplay, "LCDTask", 2048, NULL, 1, &TaskLCDHandle, 0);
  xTaskCreatePinnedToCore(TaskCloud, "CloudTask", 4096, NULL, 1, &TaskCloudHandle, 0);
}

void loop() { 
  vTaskDelete(NULL); 
}