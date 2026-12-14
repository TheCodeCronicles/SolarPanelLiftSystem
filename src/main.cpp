#include <Arduino.h>
#include <WiFi.h>
#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
#include <ArduinoJson.h>
#include <LittleFS.h>
#include <Adafruit_MPU6050.h>
#include <Adafruit_Sensor.h>
#include <Wire.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include <HX711.h>
#include <ODriveUART.h>
#include <Preferences.h> 

// --- Configuration Constants ---
#define ODRIVE_RIGHT_RX 16
#define ODRIVE_RIGHT_TX 17
#define ODRIVE_LEFT_RX 18 
#define ODRIVE_LEFT_TX 19 
#define ODRIVE_BAUDRATE 115200

#define ONE_WIRE_BUS 23
#define LOADCELL_DOUT_PIN 26
#define LOADCELL_SCK_PIN 25
#define COOLING_FAN_PIN 33

// Safety Thresholds
#define MAX_WEIGHT_KG 75.0
#define MAX_TILT_DEG 60.0
#define TEMP_FAN_ON 30.0      
#define TEMP_FAN_OFF 25.0     
#define TEMP_CRITICAL 65.0    
#define TEMP_SAFE_RESUME 45.0 

// Motor Settings
#define LIFT_SPEED_RPS 10.0    
#define RAMP_RATE 0.2          // Acceleration (RPS per 50ms loop)
#define SETTLE_DELAY_MS 500    // Time to hold Vel=0 before locking Position

// --- State Machine Enum ---
enum LiftState {
  IDLE,       
  LIFTING,    
  HOLDING,    
  COOLING,    
  FAULT       
};

LiftState currentState = IDLE;
String stateString = "IDLE";

// --- Global Objects ---
HardwareSerial odriveRightSerial(1);
HardwareSerial odriveLeftSerial(2);
ODriveUART odriveRight(odriveRightSerial);
ODriveUART odriveLeft(odriveLeftSerial);

Adafruit_MPU6050 mpu;
OneWire oneWire(ONE_WIRE_BUS);
DallasTemperature temp_sensors(&oneWire);
HX711 scale;
Preferences preferences; 

DeviceAddress motorRightAddr, motorLeftAddr;

// --- Shared Variables ---
float inclination = 0, speed = 0, weight = 0;
float RightMotorTemp = 0, LeftMotorTemp = 0, battery = 0;
float BatterryVoltage = 0;
float currentScaleFactor = 27.4917; 

// Command Flags
bool cmdUp = false;
bool cmdDown = false;
bool cmdStop = false;

// Safety Flags
bool mpuFound = false;

// Ramping Variables
float currentSpeedTarget = 0.0; // The actual speed we send to motors

// Mutex
SemaphoreHandle_t sensorMutex;

// WiFi
const char* apSSID = "SolarLift_AP";
const char* apPassword = "12345678";
AsyncWebServer server(80);
AsyncWebSocket ws("/ws");

// ---------------- Helper Functions ----------------

String getStateString(LiftState s) {
  switch(s) {
    case IDLE: return "IDLE";
    case LIFTING: return "LIFTING";
    case HOLDING: return "HOLDING";
    case COOLING: return "COOLING";
    case FAULT: return "FAULT";
    default: return "UNKNOWN";
  }
}

void logFault(String reason) {
  preferences.begin("spls-logs", false);
  String currentLogs = preferences.getString("faults", "[]");
  StaticJsonDocument<4096> doc; 
  DeserializationError error = deserializeJson(doc, currentLogs);
  if (error) doc.to<JsonArray>();
  JsonArray logs = doc.as<JsonArray>();
  String logEntry = "[" + String(millis()/1000) + "s] " + reason;
  StaticJsonDocument<4096> newDoc;
  JsonArray newLogs = newDoc.to<JsonArray>();
  newLogs.add(logEntry);
  int count = 0;
  for(JsonVariant v : logs) {
    if(count >= 19) break;
    newLogs.add(v);
    count++;
  }
  String output;
  serializeJson(newLogs, output);
  preferences.putString("faults", output);
  preferences.end();
  Serial.println("❌ Fault Logged: " + reason);
}

// ---------------- WebSocket ----------------

void sendSensorData() {
  StaticJsonDocument<500> doc;
  xSemaphoreTake(sensorMutex, portMAX_DELAY);
  doc["inclination"] = inclination;
  doc["speed"] = speed;
  doc["weight"] = weight;
  doc["right_motor_temp"] = RightMotorTemp;
  doc["left_motor_temp"] = LeftMotorTemp;
  doc["battery"] = battery;
  doc["state"] = stateString;
  xSemaphoreGive(sensorMutex);
  String json;
  serializeJson(doc, json);
  ws.textAll(json);
}

void onWsEvent(AsyncWebSocket *server, AsyncWebSocketClient *client,
               AwsEventType type, void *arg, uint8_t *data, size_t len) {
  if (type == WS_EVT_DATA) {
    AwsFrameInfo *info = (AwsFrameInfo*)arg;
    if (info->final && info->index == 0 && info->len == len && info->opcode == WS_TEXT) {
        data[len] = 0; 
        StaticJsonDocument<200> doc;
        DeserializationError error = deserializeJson(doc, (char*)data);
        if (error) return;

        String command = doc["command"].as<String>();
        Serial.print("📩 Command: "); Serial.println(command);

        if (command == "up") { cmdUp = true; cmdDown = false; cmdStop = false; }
        else if (command == "down") { cmdUp = false; cmdDown = true; cmdStop = false; }
        else if (command == "stop") { cmdUp = false; cmdDown = false; cmdStop = true; }
        else if (command == "reset") { if (currentState == FAULT) currentState = IDLE; }
    }
  }
}

// ---------------- RTOS Tasks ----------------

void fastTask(void *parameter) {
  for (;;) {
    if (mpuFound) {
      sensors_event_t a, g, temp;
      mpu.getEvent(&a, &g, &temp);
      float accX = a.acceleration.x;
      float accY = a.acceleration.y;
      float accZ = a.acceleration.z;
      float angleY = atan(-1 * accX / sqrt(pow(accY, 2) + pow(accZ, 2))) * 180 / PI;
      xSemaphoreTake(sensorMutex, portMAX_DELAY);
      inclination = -angleY;
      xSemaphoreGive(sensorMutex);
    }
    vTaskDelay(pdMS_TO_TICKS(100)); 
  }
}

void slowTask(void *parameter) {
  for (;;) {
    temp_sensors.requestTemperatures(); 
    vTaskDelay(pdMS_TO_TICKS(750)); 
    float r_temp = temp_sensors.getTempC(motorRightAddr);
    float l_temp = temp_sensors.getTempC(motorLeftAddr);
    if (r_temp < -100) r_temp = 0; 
    if (l_temp < -100) l_temp = 0;
    float vbus = odriveLeft.getParameterAsFloat("vbus_voltage");
    xSemaphoreTake(sensorMutex, portMAX_DELAY);
    RightMotorTemp = r_temp;
    LeftMotorTemp = l_temp;
    BatterryVoltage = vbus;
    battery = (BatterryVoltage - 12.0) * 100.0 / (20.0 - 12.0); 
    if (battery < 0) battery = 0;
    if (battery > 100) battery = 100;
    xSemaphoreGive(sensorMutex);
    if (r_temp > TEMP_FAN_ON || l_temp > TEMP_FAN_ON) digitalWrite(COOLING_FAN_PIN, HIGH);
    else if (r_temp < TEMP_FAN_OFF && l_temp < TEMP_FAN_OFF) digitalWrite(COOLING_FAN_PIN, LOW);
    vTaskDelay(pdMS_TO_TICKS(1000)); 
  }
}

void loadCellTask(void *parameter) {
  for (;;) {
    if (scale.is_ready()) {
      float raw = scale.get_units(5); 
      xSemaphoreTake(sensorMutex, portMAX_DELAY);
      weight = raw/1000.0; 
      xSemaphoreGive(sensorMutex);
    }
    vTaskDelay(pdMS_TO_TICKS(200)); 
  }
}

// --- HELPER: RAMP FUNCTION ---
float rampTo(float current, float target, float step) {
    if (current < target) {
        current += step;
        if (current > target) current = target;
    } else if (current > target) {
        current -= step;
        if (current < target) current = target;
    }
    return current;
}

// Task 4: Motor Control (CORE 1)
void motorTask(void *parameter) {
  odriveRightSerial.begin(ODRIVE_BAUDRATE, SERIAL_8N1, ODRIVE_RIGHT_RX, ODRIVE_RIGHT_TX);
  odriveLeftSerial.begin(ODRIVE_BAUDRATE, SERIAL_8N1, ODRIVE_LEFT_RX, ODRIVE_LEFT_TX);
  
  vTaskDelay(pdMS_TO_TICKS(1000)); 
  
  // Wait for ODrive
  int retries = 0;
  while(retries < 10) {
      if (odriveLeft.getState() != AXIS_STATE_UNDEFINED) break;
      vTaskDelay(pdMS_TO_TICKS(500));
      retries++;
  }
  
  // Track Control Mode
  int activeControlMode = 2; // Start in Velocity Mode
  
  odriveRight.setParameter("axis0.controller.config.control_mode", 2); 
  odriveLeft.setParameter("axis0.controller.config.control_mode", 2);
  vTaskDelay(pdMS_TO_TICKS(100));

  odriveRight.setState(AXIS_STATE_CLOSED_LOOP_CONTROL);
  odriveLeft.setState(AXIS_STATE_CLOSED_LOOP_CONTROL);

  // Flags for Holding Logic
  bool measuredOnce = false;
  unsigned long zeroVelocityStartTime = 0; // Timer for settling delay

  for (;;) {
    xSemaphoreTake(sensorMutex, portMAX_DELAY);
    float curWeight = weight;
    float curTilt = inclination;
    float maxTemp = (RightMotorTemp > LeftMotorTemp) ? RightMotorTemp : LeftMotorTemp;
    bool reqUp = cmdUp;
    bool reqDown = cmdDown;
    bool reqStop = cmdStop;
    xSemaphoreGive(sensorMutex);

    LiftState nextState = currentState;
    String faultReason = "";

    // 1. Safety Checks
    if (curWeight > MAX_WEIGHT_KG) {
        nextState = FAULT; faultReason = "Overweight: " + String(curWeight) + "kg";
    } else if (abs(curTilt) > MAX_TILT_DEG) {
        nextState = FAULT; faultReason = "Tilt Limit: " + String(curTilt) + "deg";
    } else if (maxTemp > TEMP_CRITICAL) {
        nextState = COOLING;
    }

    if (nextState == FAULT && currentState != FAULT) logFault(faultReason);
    currentState = nextState;

    // 2. Determine Target Speed
    float targetRPS = 0.0;

    switch (currentState) {
      case IDLE:
      case HOLDING:
        targetRPS = 0.0;
        if (reqUp) currentState = LIFTING;
        else if (reqDown) currentState = LIFTING;
        else if (reqStop) currentState = HOLDING;
        break;

      case LIFTING:
        if (reqStop) {
           currentState = HOLDING;
           targetRPS = 0.0;
        } else if (reqUp) {
           targetRPS = LIFT_SPEED_RPS; 
        } else if (reqDown) {
           targetRPS = -LIFT_SPEED_RPS; 
        } else {
           currentState = IDLE;
           targetRPS = 0.0;
        }
        break;

      case COOLING:
      case FAULT:
        targetRPS = 0.0;
        if (currentState == COOLING && maxTemp < TEMP_SAFE_RESUME) currentState = IDLE;
        if (currentState == FAULT && reqStop && curWeight < MAX_WEIGHT_KG) currentState = IDLE; 
        break;
    }

    // 3. Apply Ramping
    currentSpeedTarget = rampTo(currentSpeedTarget, targetRPS, RAMP_RATE);

    // 4. Send Command (Hybrid Logic)
    
    // Check if we are effectively stopped
    if (abs(currentSpeedTarget) < 0.01) {
        
        // Start Timer if not already started
        if (zeroVelocityStartTime == 0) zeroVelocityStartTime = millis();

        // Calculate how long we have been at zero speed
        unsigned long timeAtZero = millis() - zeroVelocityStartTime;

        if (timeAtZero < SETTLE_DELAY_MS) {
            // PHASE 1: SETTLING (Hold Velocity = 0)
            // Ensure Velocity Mode
            if (activeControlMode != 2) {
                 odriveRight.setParameter("axis0.controller.config.control_mode", 2);
                 odriveLeft.setParameter("axis0.controller.config.control_mode", 2);
                 activeControlMode = 2;
            }
            odriveLeft.setVelocity(0);
            odriveRight.setVelocity(0);
            measuredOnce = false; // Not locked yet
        } 
        else {
            // PHASE 2: LOCKING (Switch to Position + Torque Bite)
            if (!measuredOnce) {
                 // Switch to Position Mode
                 if (activeControlMode != 3) {
                     odriveRight.setParameter("axis0.controller.config.control_mode", 3);
                     odriveLeft.setParameter("axis0.controller.config.control_mode", 3);
                     activeControlMode = 3;
                 }

                 // Execute "Bite"
                 odriveLeft.setPosition(odriveLeft.getPosition(), 0, 2.0);
                 odriveRight.setPosition(odriveRight.getPosition(), 0, -2.0);
                 
                 measuredOnce = true;
            }
            // Motor actively holding position now, no need to spam commands
        }
    } 
    else {
        // We are moving (Ramping or Full Speed)
        zeroVelocityStartTime = 0; // Reset timer
        measuredOnce = false;      // Unlock

        // Ensure Velocity Mode
        if (activeControlMode != 2) {
             odriveRight.setParameter("axis0.controller.config.control_mode", 2);
             odriveLeft.setParameter("axis0.controller.config.control_mode", 2);
             activeControlMode = 2;
        }

        odriveLeft.setVelocity(currentSpeedTarget);
        odriveRight.setVelocity(-currentSpeedTarget);
    }

    // Update Feedback
    xSemaphoreTake(sensorMutex, portMAX_DELAY);
    stateString = getStateString(currentState);
    ODriveFeedback fb = odriveLeft.getFeedback();
    speed = fb.vel; 
    xSemaphoreGive(sensorMutex);

    vTaskDelay(pdMS_TO_TICKS(50)); // 20Hz Loop
  }
}

void websocketTask(void *parameter) {
  for (;;) {
    sendSensorData();
    vTaskDelay(pdMS_TO_TICKS(500)); 
  }
}

// ---------------- Setup ----------------
void setup() {
  Serial.begin(115200);
  pinMode(COOLING_FAN_PIN, OUTPUT);
  digitalWrite(COOLING_FAN_PIN, LOW);

  preferences.begin("spls-config", false);
  currentScaleFactor = preferences.getFloat("scaleFactor", 27.4917);
  preferences.end();

  if (!LittleFS.begin()) { Serial.println("❌ LittleFS Failed"); return; }
  WiFi.softAP(apSSID, apPassword);
  
  // API Routes
  server.on("/api/sensors", HTTP_GET, [](AsyncWebServerRequest *request){
     StaticJsonDocument<500> doc;
     xSemaphoreTake(sensorMutex, portMAX_DELAY);
     doc["inclination"] = inclination; doc["speed"] = speed; doc["weight"] = weight;
     doc["right_motor_temp"] = RightMotorTemp; doc["left_motor_temp"] = LeftMotorTemp;
     doc["battery"] = battery; doc["state"] = stateString;
     xSemaphoreGive(sensorMutex);
     String json; serializeJson(doc, json); request->send(200, "application/json", json); 
  });
  server.on("/api/faults", HTTP_GET, [](AsyncWebServerRequest *request){
     preferences.begin("spls-logs", true);
     String logs = preferences.getString("faults", "[]");
     preferences.end();
     request->send(200, "application/json", logs);
  });
  server.on("/api/faults/clear", HTTP_POST, [](AsyncWebServerRequest *request){
     preferences.begin("spls-logs", false); preferences.putString("faults", "[]"); preferences.end();
     request->send(200, "text/plain", "Logs Cleared");
  });
  server.on("/api/calibrate/tare", HTTP_POST, [](AsyncWebServerRequest *request){
     scale.tare(); request->send(200, "text/plain", "Tared");
  });
  server.on("/api/calibrate/set", HTTP_POST, [](AsyncWebServerRequest *request){
     if(request->hasParam("weight", true)) {
        float known = request->getParam("weight", true)->value().toFloat();
        if (known > 0) {
            float raw = scale.get_value(10); 
            currentScaleFactor = raw / known;
            scale.set_scale(currentScaleFactor);
            preferences.begin("spls-config", false); preferences.putFloat("scaleFactor", currentScaleFactor); preferences.end();
            request->send(200, "text/plain", "Calibrated");
        } else request->send(400, "text/plain", "Invalid");
     } else request->send(400, "text/plain", "Missing weight");
  });

  server.serveStatic("/", LittleFS, "/").setDefaultFile("index.html");
  ws.onEvent(onWsEvent);
  server.addHandler(&ws);
  server.begin();

  Wire.begin();
  if (!mpu.begin()) mpuFound = false;
  else { mpuFound = true; mpu.setAccelerometerRange(MPU6050_RANGE_8_G); mpu.setFilterBandwidth(MPU6050_BAND_21_HZ); }

  temp_sensors.begin();
  temp_sensors.setWaitForConversion(false); 
  if (temp_sensors.getDeviceCount() > 0) {
    temp_sensors.getAddress(motorRightAddr, 0);
    temp_sensors.getAddress(motorLeftAddr, 1);
  }

  scale.begin(LOADCELL_DOUT_PIN, LOADCELL_SCK_PIN);
  scale.set_scale(currentScaleFactor);
  scale.tare();

  sensorMutex = xSemaphoreCreateMutex();
  xTaskCreatePinnedToCore(fastTask, "MPU", 4096, NULL, 1, NULL, 1); 
  xTaskCreatePinnedToCore(slowTask, "Temp", 4096, NULL, 1, NULL, 1); 
  xTaskCreatePinnedToCore(loadCellTask, "Scale", 4096, NULL, 1, NULL, 1); 
  xTaskCreatePinnedToCore(motorTask, "Motor", 8192, NULL, 2, NULL, 1); 
  xTaskCreatePinnedToCore(websocketTask, "WS", 4096, NULL, 1, NULL, 0); 
}

void loop() {
  ws.cleanupClients();
  delay(10); 
}