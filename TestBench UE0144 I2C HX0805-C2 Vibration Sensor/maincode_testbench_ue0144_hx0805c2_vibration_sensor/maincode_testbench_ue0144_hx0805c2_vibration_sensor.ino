/*
Firmware tesbtench ue0144 DevLab I2C HX0805-C2 Vibration Sensor
*/

// ==== LIBRERIAS ====
#include <Arduino.h>
#include <Wire.h>
#include <ArduinoJson.h>
#include <HardwareSerial.h>
#include <DevLab_HX0805C2.h>

// ==== DECLARACIÓN DE PINES ====
#define RUN_BUTTON 2  // >> Botón físico de arranque (NO entre 3V3 y GPIO2)
#define RX2_PIN 15    // >> GPIO como RXD
#define TX2_PIN 19    // >> GPIO como TXD
#define SDA_PIN 6     // >> PIN SDA de I2C
#define SCL_PIN 7     // >> PIN SCL de I2C

// ==== DECLARACIÓN DE VARIABLES GLOBALES ====
const uint8_t DEFAULT_ADDRESS = 0x25;
#define I2C_FREQ 400000  // 400 kHz BUS I2C
#define DEVICE_DELAY 30
uint8_t found_devices[128];
uint8_t device_count = 0;
bool i2c_initialized = false;
bool i2c_safe_mode = false;

// Control de debounce no bloqueante para RUN_BUTTON
bool lastButtonReading = LOW;
bool buttonPressed = false;
uint32_t lastDebounceTime = 0;
constexpr uint32_t DEBOUNCE_MS = 60;

// ==== CREACIÓN DE OBJETOS ====
HardwareSerial PagWeb(1);
StaticJsonDocument<1024> receiveJSON;
StaticJsonDocument<1024> sendJSON;
Stream* activePort = nullptr;
DevLab_SCD4x scd(Wire, DevLab_SCD4x::DEFAULT_ADDRESS, I2C_FREQ);

// ==== FUNCIONALIDADES ====
// ==== LECTURA NO BLOQUEANTE DE BOTONERA ====
void pollRunButton() {
  bool reading = digitalRead(RUN_BUTTON);
  if (reading != lastButtonReading) {
    lastDebounceTime = millis();
    lastButtonReading = reading;
  }

  if ((millis() - lastDebounceTime) > DEBOUNCE_MS) {
    if (reading == HIGH && !buttonPressed) {
      buttonPressed = true;
    } else if (reading == LOW && buttonPressed) {
      buttonPressed = false;
      sendJSON.clear();
      sendJSON["Run"] = "OK";
      serializeJson(sendJSON, Serial);
      Serial.println();
      serializeJson(sendJSON, PagWeb);
      PagWeb.println();
    }
  }
}

// ==== FUNCIONES DE UTILIDAD EN MANIPULACIÓN DE BUS I2C ====
bool waitForPinHigh(uint8_t pin, uint32_t timeout_us) {
  uint32_t started = micros();
  while (!digitalRead(pin)) {
    if ((uint32_t)(micros() - started) >= timeout_us) return false;
    delayMicroseconds(10);
  }
  return true;
}

bool clearI2CBus() {
  pinMode(SDA_PIN, INPUT_PULLUP);
  pinMode(SCL_PIN, INPUT_PULLUP);
  delay(2);

  if (!waitForPinHigh(SCL_PIN, 20000)) return false;

  for (uint8_t pulse = 0; pulse < 18 && !digitalRead(SDA_PIN); pulse++) {
    digitalWrite(SCL_PIN, LOW);
    pinMode(SCL_PIN, OUTPUT);
    delayMicroseconds(5);
    pinMode(SCL_PIN, INPUT_PULLUP);
    if (!waitForPinHigh(SCL_PIN, 2000)) return false;
    delayMicroseconds(5);
  }

  digitalWrite(SCL_PIN, LOW);
  pinMode(SCL_PIN, OUTPUT);
  digitalWrite(SDA_PIN, LOW);
  pinMode(SDA_PIN, OUTPUT);
  delayMicroseconds(5);
  pinMode(SCL_PIN, INPUT_PULLUP);
  if (!waitForPinHigh(SCL_PIN, 2000)) {
    pinMode(SDA_PIN, INPUT_PULLUP);
    return false;
  }
  delayMicroseconds(5);
  pinMode(SDA_PIN, INPUT_PULLUP);
  delayMicroseconds(5);

  return digitalRead(SDA_PIN) && digitalRead(SCL_PIN);
}

bool initializeI2CBus(bool verbose) {
  if (i2c_initialized) {
    Wire.end();
    i2c_initialized = false;
    delay(2);
  }

  bool was_blocked = !digitalRead(SDA_PIN) || !digitalRead(SCL_PIN);
  if (!clearI2CBus()) {
    i2c_safe_mode = true;
    if (verbose) Serial.println("[ERROR] Could not release the I2C bus");
    return false;
  }

  Wire.begin(SDA_PIN, SCL_PIN);
  Wire.setClock(I2C_FREQ);
  Wire.setTimeout(50);

  i2c_initialized = true;
  i2c_safe_mode = false;

  if (verbose) {
    Serial.println(was_blocked ? "[OK] Bus I2C recuperado e inicializado" : "[OK] I2C inicializado");
  }
  return true;
}

void scanDevices() {
  sendJSON.clear();

  if (i2c_safe_mode) {
    sendJSON["scan"] = "FAIL";
    sendJSON["error"] = "SAFE_MODE";
    serializeJson(sendJSON, *activePort);
    activePort->println();
    return;
  }

  device_count = 0;
  bool target_found = false;
  Wire.setTimeout(50);

  JsonArray devicesArray = sendJSON.createNestedArray("devices");

  for (uint8_t addr = 0x08; addr <= 0x77; addr++) {
    Wire.beginTransmission(addr);
    if (Wire.endTransmission() == 0) {
      found_devices[device_count++] = addr;

      // Si la dirección es 0x62, activamos la bandera
      if (addr == DEFAULT_ADDRESS) {
        target_found = true;
      }

      char hexStr[5];
      sprintf(hexStr, "0x%02X", addr);
      devicesArray.add(hexStr);

      delay(DEVICE_DELAY);
    }
  }

  if (target_found) {
    sendJSON["Result"] = "OK";
  } else {
    sendJSON["scan"] = "FAIL";
    sendJSON["error"] = "0x62_NOT_FOUND";
  }

  sendJSON["count"] = device_count;
  serializeJson(sendJSON, *activePort);
  activePort->println();
}

void setup() {
  Serial.begin(115200);
  PagWeb.begin(115200, SERIAL_8N1, RX2_PIN, TX2_PIN);
  delay(1000);

  pinMode(RUN_BUTTON, INPUT_PULLDOWN);
  pinMode(SDA_PIN, INPUT_PULLUP);
  pinMode(SCL_PIN, INPUT_PULLUP);
  delay(10);

  sendJSON.clear();
  if (!initializeI2CBus(false)) {  // false evita mezclar texto plano con JSON
    sendJSON["i2c_bus"] = "not initialized";
  } else {
    sendJSON["i2c_bus"] = "OK";
  }
  sendJSON["System"] = "Ready";
  sendJSON["Module"] = "SCD41 Air Quality Sensor DevLab";

  serializeJson(sendJSON, Serial);
  Serial.println();
  serializeJson(sendJSON, PagWeb);
  PagWeb.println();
}

void loop() {
  // 1. Revisa la botonera física sin bloquear
  pollRunButton();

  // 2. Procesa comandos JSON entrantes
  if (Serial.available() || PagWeb.available()) {

    if (Serial.available()) {
      activePort = &Serial;
    } else if (PagWeb.available()) {
      activePort = &PagWeb;
    }

    String JSONin = activePort->readStringUntil('\n');
    DeserializationError error = deserializeJson(receiveJSON, JSONin);

    if (error) {
      sendJSON.clear();
      sendJSON["status"] = "FAIL";
      sendJSON["error"] = String("Invalid JSON: ") + error.c_str();
      serializeJson(sendJSON, *activePort);
      activePort->println();
    } else {

      String Function = receiveJSON["Function"];

      int opc = 0;
      if (Function == "ping") opc = 1;              // {"Function":"ping"}
      else if (Function == "scan") opc = 2;         // {"Function":"scan"}
      else if (Function == "read_sensor") opc = 3;  // {"Function":"read_sensor"}
      else if (Function == "info") opc = 4;         // {"Function":"info"}
      else if (Function == "restart") opc = 8;      // {"Function":"restart"}

      switch (opc) {
        case 1:
          {
            sendJSON.clear();
            sendJSON["ping"] = "pong";
            serializeJson(sendJSON, *activePort);
            activePort->println();
            break;
          }

        case 2:
          {
            sendJSON.clear();
            scanDevices();
            break;
          }

        case 3:
          {
            sendJSON.clear();

            if (!scd.begin(SDA_PIN, SCL_PIN, I2C_FREQ)) {
              sendJSON["read"] = "FAIL";
              sendJSON["error"] = String("SCD4x not found: ") + DevLab_SCD4x::errorString(scd.lastError());
              serializeJson(sendJSON, *activePort);
              activePort->println();
              break;
            }

            if (!scd.isConnected()) {
              sendJSON["read"] = "FAIL";
              sendJSON["error"] = "SCD4x disconnected";
              serializeJson(sendJSON, *activePort);
              activePort->println();
              break;
            }

            DevLab_SCD4x::Measurement m;
            if (!scd.read(m)) {
              sendJSON["read"] = "FAIL";
              sendJSON["error"] = DevLab_SCD4x::errorString(scd.lastError());
              serializeJson(sendJSON, *activePort);
              activePort->println();
              break;
            }

            sendJSON["Result"] = "OK";
            sendJSON["co2"] = m.co2;
            sendJSON["temp"] = roundf(m.temperatureC * 100.0f) / 100.0f;
            sendJSON["hum"] = roundf(m.humidity * 100.0f) / 100.0f;
            serializeJson(sendJSON, *activePort);
            activePort->println();
            break;
          }

        case 4:
          {
            sendJSON.clear();
            sendJSON["System"] = "Ready";
            sendJSON["Module"] = "SCD41 Air Quality Sensor DevLab";
            serializeJson(sendJSON, *activePort);
            activePort->println();
            break;
          }

        case 8:
          {
            ESP.restart();
            break;
          }
      }
    }
  }
}