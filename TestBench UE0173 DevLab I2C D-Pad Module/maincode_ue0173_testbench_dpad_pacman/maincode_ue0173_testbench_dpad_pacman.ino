// ==== LIBRERIAS ====
#include <Arduino.h>
#include <Wire.h>
#include <ArduinoJson.h>
#include <HardwareSerial.h>
#include <DevLab_DPad.h>

// ==== DECLARACIÓN DE PINES ====
#define RUN_BUTTON 2  // >> Botonera física de arranque (D12 / GPIO2, activo en HIGH hacia 3V3)
#define RX2_PIN 15    // >> GPIO como RXD (UART1 / D4)
#define TX2_PIN 19    // >> GPIO como TXD (UART1 / D5)
#define SDA_PIN 6     // >> PIN SDA de I2C (QWIIC)
#define SCL_PIN 7     // >> PIN SCL de I2C (QWIIC)

// ==== CONFIGURACIÓN I2C Y D-PAD ====
#define I2C_BUS Wire
constexpr uint32_t I2C_FREQ = 400000UL;  // Bajar a 100000UL si hay ruido en pogo pins
constexpr uint32_t DEVICE_DELAY = 15;
constexpr uint32_t DPAD_POLL_MS = 10;
constexpr uint8_t MAX_READ_ERRORS = 5;

// Única fuente de verdad para la dirección del módulo
constexpr uint8_t TARGET_ADDRESS = 0x27U;

struct DPadButton {
  uint8_t mask;
  const char* name;
};

constexpr DPadButton BUTTONS[4] = {
  { DevLab_DPad::S1, "S1" },
  { DevLab_DPad::S2, "S2" },
  { DevLab_DPad::S3, "S3" },
  { DevLab_DPad::S4, "S4" },
};

// ==== VARIABLES GLOBALES ====
uint8_t found_devices[128];
uint8_t device_count = 0;
bool i2c_initialized = false;
bool i2c_safe_mode = false;

// Estado del modo streaming del juego
bool dpadTestActive = false;
uint32_t totalPressCount = 0;
uint32_t buttonPressCount[4] = { 0, 0, 0, 0 };
uint8_t readErrorCount = 0;
uint32_t lastDpadPollMs = 0;
Stream* dpadPort = nullptr;

// Control de debounce no bloqueante para RUN_BUTTON
bool lastRunReading = LOW;
bool runButtonPressed = false;
uint32_t lastRunDebounceMs = 0;
constexpr uint32_t RUN_DEBOUNCE_MS = 60;

// Buffers seriales no bloqueantes
String usbBuffer = "";
String webBuffer = "";

// ==== OBJETOS ====
HardwareSerial PagWeb(1);
StaticJsonDocument<1024> receiveJSON;
StaticJsonDocument<1024> sendJSON;
DevLab_DPad dpad(I2C_BUS, TARGET_ADDRESS, I2C_FREQ);

// ==== PROTOTIPOS ====
void processJsonLine(Stream& port, const String& line);
void scanDevices(Stream& port);
void pollDpadGame();
void pollRunButton();

// ==== UTILIDADES DE BUS I2C ====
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

bool initializeI2CBus() {
  if (i2c_initialized) {
    Wire.end();
    i2c_initialized = false;
    delay(2);
  }

  if (!clearI2CBus()) {
    i2c_safe_mode = true;
    return false;
  }

  Wire.begin(SDA_PIN, SCL_PIN);
  Wire.setClock(I2C_FREQ);
  Wire.setTimeout(50);

  i2c_initialized = true;
  i2c_safe_mode = false;
  return true;
}

// ==== LECTURA NO BLOQUEANTE DE BOTONERA FÍSICA ====
void pollRunButton() {
  bool reading = digitalRead(RUN_BUTTON);
  if (reading != lastRunReading) {
    lastRunDebounceMs = millis();
    lastRunReading = reading;
  }

  if ((millis() - lastRunDebounceMs) > RUN_DEBOUNCE_MS) {
    if (reading == HIGH && !runButtonPressed) {
      runButtonPressed = true;
    } else if (reading == LOW && runButtonPressed) {
      runButtonPressed = false;

      // Evita ruido serial si la prueba del D-Pad ya está corriendo
      if (!dpadTestActive) {
        sendJSON.clear();
        sendJSON["Run"] = "OK";
        serializeJson(sendJSON, Serial);
        Serial.println();
        serializeJson(sendJSON, PagWeb);
        PagWeb.println();
      }
    }
  }
}

// ==== ESCANEO I2C ====
void scanDevices(Stream& port) {
  dpadTestActive = false;
  sendJSON.clear();

  if (i2c_safe_mode) {
    sendJSON["scan"] = "FAIL";
    sendJSON["error"] = "SAFE_MODE";
    serializeJson(sendJSON, port);
    port.println();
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

      if (addr == TARGET_ADDRESS) {
        target_found = true;
      }

      char hexStr[6];
      sprintf(hexStr, "0x%02X", addr);
      devicesArray.add(hexStr);

      delay(DEVICE_DELAY);
    }
  }

  if (target_found) {
    sendJSON["scan"] = "OK";
    sendJSON["Result"] = "OK";
  } else {
    char errBuf[24];
    sprintf(errBuf, "0x%02X_NOT_FOUND", TARGET_ADDRESS);
    sendJSON["scan"] = "FAIL";
    sendJSON["error"] = errBuf;
  }

  sendJSON["count"] = device_count;
  serializeJson(sendJSON, port);
  port.println();
}

// ==== LECTURA SERIAL NO BLOQUEANTE ====
void pollSerialPort(Stream& port, String& buffer) {
  while (port.available() > 0) {
    char c = (char)port.read();
    if (c == '\r') continue;

    if (c == '\n') {
      buffer.trim();
      if (buffer.length() > 0) {
        processJsonLine(port, buffer);
      }
      buffer = "";
    } else {
      if (buffer.length() < 512) {
        buffer += c;
      } else {
        buffer = "";
      }
    }
  }
}

// ==== PROCESAMIENTO DE COMANDOS JSON ====
void processJsonLine(Stream& port, const String& line) {
  DeserializationError error = deserializeJson(receiveJSON, line);

  if (error) {
    sendJSON.clear();
    sendJSON["status"] = "FAIL";
    sendJSON["error"] = String("Invalid JSON: ") + error.c_str();
    serializeJson(sendJSON, port);
    port.println();
    return;
  }

  String Function = receiveJSON["Function"] | "";

  int opc = 0;
  if (Function == "ping") opc = 1;
  else if (Function == "scan") opc = 2;
  else if (Function == "start_dpad") opc = 3;
  else if (Function == "stop_dpad") opc = 4;
  else if (Function == "restart") opc = 5;
  else if (Function == "hardRestart") opc = 6;
  else if (Function == "info") opc = 7;

  switch (opc) {
    case 1:
      {
        sendJSON.clear();
        sendJSON["ping"] = "pong";
        serializeJson(sendJSON, port);
        port.println();
        break;
      }

    case 2:
      {
        scanDevices(port);
        break;
      }

    case 3:
      {
        totalPressCount = 0;
        readErrorCount = 0;
        for (uint8_t i = 0; i < 4; i++) buttonPressCount[i] = 0;

        dpadPort = &port;
        sendJSON.clear();

        if (!dpad.beginRecovered(SDA_PIN, SCL_PIN) || !dpad.isConnected()) {
          dpadTestActive = false;
          sendJSON["event"] = "disconnected";
          serializeJson(sendJSON, port);
          port.println();
          return;
        }

        // Detecta switches en corto o presionados al arrancar
        if (dpad.update()) {
          bool anyStuck = false;
          JsonArray stuckArr = sendJSON.createNestedArray("buttons");

          for (uint8_t i = 0; i < 4; i++) {
            if (dpad.wasPressed(BUTTONS[i].mask)) {
              anyStuck = true;
              stuckArr.add(BUTTONS[i].name);
            }
          }

          if (anyStuck) {
            dpadTestActive = false;
            sendJSON["event"] = "stuck";
            serializeJson(sendJSON, port);
            port.println();
            return;
          }
          sendJSON.clear();
        }

        dpadTestActive = true;
        lastDpadPollMs = millis();

        sendJSON["dpad"] = "STARTED";
        sendJSON["Result"] = "OK";
        serializeJson(sendJSON, port);
        port.println();
        break;
      }

    case 4:
      {
        dpadTestActive = false;
        dpadPort = nullptr;

        sendJSON.clear();
        sendJSON["dpad"] = "STOPPED";
        sendJSON["count"] = totalPressCount;
        serializeJson(sendJSON, port);
        port.println();
        break;
      }

    case 5:
      {
        dpadTestActive = false;
        dpadPort = nullptr;
        totalPressCount = 0;
        readErrorCount = 0;
        for (uint8_t i = 0; i < 4; i++) buttonPressCount[i] = 0;
        bool i2cOk = initializeI2CBus();

        sendJSON.clear();
        sendJSON["restart"] = i2cOk ? "OK" : "FAIL";
        serializeJson(sendJSON, port);
        port.println();
        break;
      }

    case 6:
      sendJSON.clear();
      sendJSON["hardRestart"] = "OK";
      serializeJson(sendJSON, port);
      port.println();
      delay(50);
      ESP.restart();
      break;


    case 7:
      sendJSON.clear();
      sendJSON["System"] = "Ready";
      sendJSON["Module"] = "Atom D-Pad 4-Button DevLab";
      serializeJson(sendJSON, port);
      port.println();
      break;

    default:
      sendJSON.clear();
      sendJSON["status"] = "FAIL";
      sendJSON["error"] = "Unknown Function: " + Function;
      serializeJson(sendJSON, port);
      port.println();
      break;
  }
}

// ==== MUESTREO CONTINUO NO BLOQUEANTE DEL D-PAD ====
void pollDpadGame() {
  if (!dpadTestActive || dpadPort == nullptr) return;

  uint32_t now = millis();
  if ((now - lastDpadPollMs) < DPAD_POLL_MS) return;
  lastDpadPollMs = now;

  if (!dpad.isConnected()) {
    dpadTestActive = false;
    sendJSON.clear();
    sendJSON["event"] = "disconnected";
    serializeJson(sendJSON, *dpadPort);
    dpadPort->println();
    return;
  }

  if (!dpad.update()) {
    readErrorCount++;
    if (readErrorCount >= MAX_READ_ERRORS) {
      dpadTestActive = false;
      sendJSON.clear();
      sendJSON["event"] = "disconnected";
      sendJSON["error"] = "I2C_READ_FAILED";
      serializeJson(sendJSON, *dpadPort);
      dpadPort->println();
    }
    return;
  }

  readErrorCount = 0;

  for (uint8_t i = 0; i < 4; i++) {
    if (dpad.wasPressed(BUTTONS[i].mask)) {
      totalPressCount++;
      buttonPressCount[i]++;
      sendJSON.clear();
      sendJSON["event"] = "pressed";
      sendJSON["button"] = BUTTONS[i].name;
      sendJSON["count"] = buttonPressCount[i];
      serializeJson(sendJSON, *dpadPort);
      dpadPort->println();
    }

    if (dpad.wasReleased(BUTTONS[i].mask)) {
      sendJSON.clear();
      sendJSON["event"] = "released";
      sendJSON["button"] = BUTTONS[i].name;
      sendJSON["count"] = buttonPressCount[i];
      serializeJson(sendJSON, *dpadPort);
      dpadPort->println();
    }
  }
}

// ==== SETUP ====
void setup() {
  Serial.begin(115200);
  PagWeb.begin(115200, SERIAL_8N1, RX2_PIN, TX2_PIN);

  uint32_t startWait = millis();
  while (!Serial && (millis() - startWait < 1200)) {
    delay(10);
  }

  pinMode(SDA_PIN, INPUT_PULLUP);
  pinMode(SCL_PIN, INPUT_PULLUP);
  pinMode(RUN_BUTTON, INPUT_PULLDOWN);
  delay(10);

  bool i2cOk = initializeI2CBus();

  char addrHex[6];
  sprintf(addrHex, "0x%02X", TARGET_ADDRESS);

  sendJSON.clear();
  sendJSON["i2c_bus"] = i2cOk ? "OK" : "not initialized";
  sendJSON["target_addr"] = addrHex;
  sendJSON["System"] = "Ready";
  sendJSON["Module"] = "Atom D-Pad 4-Button DevLab v1";

  serializeJson(sendJSON, Serial);
  Serial.println();
  serializeJson(sendJSON, PagWeb);
  PagWeb.println();
}

// ==== LOOP ====
void loop() {
  // 1. Escucha botonera física de arranque sin bloquear
  pollRunButton();

  // 2. Escucha comandos de ambos puertos sin bloquear
  pollSerialPort(Serial, usbBuffer);
  pollSerialPort(PagWeb, webBuffer);

  // 3. Si el juego está activo, emite eventos S1-S4 cada 10 ms
  pollDpadGame();
}