/*
  Firmware testbench UE0144 DevLab I2C HX0805-C2 Vibration Sensor
  Controlador: Pulsar ESP32-C6
*/

// ==== LIBRERIAS ====
#include <Arduino.h>
#include <Wire.h>
#include <ArduinoJson.h>
#include <HardwareSerial.h>
#include <DevLab_HX0805C2.h>

// ==== DECLARACIÓN DE PINES ====
#define RUN_BUTTON 2  // >> Botón físico de arranque (NO entre 3V3 y GPIO2)
#define RX2_PIN 15    // >> GPIO como RXD (UART1)
#define TX2_PIN 19    // >> GPIO como TXD (UART1)
#define SDA_PIN 6     // >> PIN SDA de I2C (QWIIC)
#define SCL_PIN 7     // >> PIN SCL de I2C (QWIIC)

// ==== CONFIGURACIÓN I2C Y SENSOR ====
#define I2C_BUS Wire
constexpr uint32_t I2C_FREQ = 400000UL;                               // Bajar a 100000UL si hay ruido en pogo pins
constexpr uint8_t SENSOR_ADDRESS = DevLab_HX0805C2::kFactoryAddress;  // 0x25 de fábrica
constexpr uint16_t DEVICE_DELAY = 20;
constexpr uint32_t DEFAULT_STREAM_INTERVAL_MS = 100UL;
constexpr uint8_t MAX_READ_ERRORS = 5;

// ==== DECLARACIÓN DE VARIABLES GLOBALES ====
uint8_t found_devices[128];
uint8_t device_count = 0;
bool i2c_initialized = false;
bool i2c_safe_mode = false;

// Estado del modo streaming del sensor de vibración
bool vibrationStreamActive = false;
uint32_t streamIntervalMs = DEFAULT_STREAM_INTERVAL_MS;
uint32_t lastStreamMs = 0;
uint8_t readErrorCount = 0;
Stream* streamPort = nullptr;

// Control de debounce no bloqueante para RUN_BUTTON
bool lastButtonReading = LOW;
bool buttonPressed = false;
uint32_t lastDebounceTime = 0;
constexpr uint32_t DEBOUNCE_MS = 60UL;

// Buffers seriales no bloqueantes
String usbBuffer = "";
String webBuffer = "";

// ==== CREACIÓN DE OBJETOS ====
HardwareSerial PagWeb(1);
StaticJsonDocument<1024> receiveJSON;
StaticJsonDocument<1024> sendJSON;
DevLab_HX0805C2 sensor(I2C_BUS, SENSOR_ADDRESS, I2C_FREQ);

// ==== PROTOTIPOS ====
void processJsonLine(Stream& port, const String& line);
void scanDevices(Stream& port);
void pollRunButton();
void pollVibrationStream();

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
    I2C_BUS.end();
    i2c_initialized = false;
    delay(2);
  }

  if (!clearI2CBus()) {
    i2c_safe_mode = true;
    return false;
  }

  I2C_BUS.begin(SDA_PIN, SCL_PIN);
  I2C_BUS.setClock(I2C_FREQ);
  I2C_BUS.setTimeout(50);

  i2c_initialized = true;
  i2c_safe_mode = false;
  return true;
}

// ==== LECTURA NO BLOQUEANTE DE BOTONERA FÍSICA ====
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

      // Evita interferir con el stream si la prueba ya está en curso
      if (!vibrationStreamActive) {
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
  vibrationStreamActive = false;
  streamPort = nullptr;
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
  I2C_BUS.setTimeout(50);

  JsonArray devicesArray = sendJSON.createNestedArray("devices");

  for (uint8_t addr = 0x08; addr <= 0x77; addr++) {
    I2C_BUS.beginTransmission(addr);
    if (I2C_BUS.endTransmission() == 0) {
      found_devices[device_count++] = addr;

      if (addr == SENSOR_ADDRESS) {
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
    sprintf(errBuf, "0x%02X_NOT_FOUND", SENSOR_ADDRESS);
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
  if (Function == "ping") opc = 1;                                               // {"Function":"ping"}
  else if (Function == "scan") opc = 2;                                          // {"Function":"scan"}
  else if (Function == "read_sensor" || Function == "start_vibration") opc = 3;  // {"Function":"start_vibration"}
  else if (Function == "info") opc = 4;                                          // {"Function":"info"}
  else if (Function == "stop_sensor" || Function == "stop_vibration") opc = 5;   // {"Function":"stop_vibration"}
  else if (Function == "restart") opc = 8;                                       // {"Function":"restart"}
  else if (Function == "hardRestart") opc = 9;                                   // {"Function":"hardRestart"}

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
        sendJSON.clear();
        vibrationStreamActive = false;
        readErrorCount = 0;
        streamPort = &port;

        // Intervalo opcional desde JSON, ej: {"Function":"start_vibration","interval":100}
        uint32_t reqInterval = receiveJSON["interval"] | DEFAULT_STREAM_INTERVAL_MS;
        if (reqInterval < 25UL) reqInterval = 25UL;
        if (reqInterval > 1000UL) reqInterval = 1000UL;
        streamIntervalMs = reqInterval;

        sensor.beginRecovered(SDA_PIN, SCL_PIN);
        if (!sensor.busReady()) {
          i2c_safe_mode = true;
          sendJSON["stream"] = "FAIL";
          sendJSON["Result"] = "FAIL";
          sendJSON["error"] = "I2C_BUS_BLOCKED";
          serializeJson(sendJSON, port);
          port.println();
          break;
        }
        i2c_initialized = true;
        i2c_safe_mode = false;

        if (!sensor.locate()) {
          sendJSON["stream"] = "FAIL";
          sendJSON["Result"] = "FAIL";
          sendJSON["error"] = "HX0805_NOT_FOUND";
          serializeJson(sendJSON, port);
          port.println();
          break;
        }

        // Lectura de configuración interna del módulo (si está disponible)
        DevLab_HX0805C2::Config config;
        if (sensor.readConfig(config)) {
          sendJSON["windowMs"] = config.windowMs;
          sendJSON["minTransitions"] = config.minTransitions;
        }

        vibrationStreamActive = true;
        // Fuerza la primera lectura en la siguiente iteración de loop()
        lastStreamMs = millis() - streamIntervalMs;

        sendJSON["stream"] = "STARTED";
        sendJSON["Result"] = "OK";
        sendJSON["interval"] = streamIntervalMs;
        serializeJson(sendJSON, port);
        port.println();
        break;
      }

    case 4:
      {
        char addrHex[6];
        sprintf(addrHex, "0x%02X", SENSOR_ADDRESS);

        sendJSON.clear();
        sendJSON["i2c_bus"] = i2c_initialized ? "OK" : "not initialized";
        sendJSON["target_addr"] = addrHex;
        sendJSON["System"] = "Ready";
        sendJSON["Module"] = "HX0805-C2 Vibration Sensor DevLab";
        serializeJson(sendJSON, port);
        port.println();
        break;
      }

    case 5:
      {
        vibrationStreamActive = false;
        streamPort = nullptr;
        readErrorCount = 0;

        sendJSON.clear();
        sendJSON["stream"] = "STOPPED";
        sendJSON["Result"] = "OK";
        serializeJson(sendJSON, port);
        port.println();
        break;
      }

    case 8:
      {
        // Reinicio suave para no desconectar el puerto COM USB-C
        vibrationStreamActive = false;
        streamPort = nullptr;
        readErrorCount = 0;
        bool i2cOk = initializeI2CBus();

        sendJSON.clear();
        sendJSON["restart"] = i2cOk ? "OK" : "FAIL";
        serializeJson(sendJSON, port);
        port.println();
        break;
      }

    case 9:
      {
        sendJSON.clear();
        sendJSON["hardRestart"] = "OK";
        serializeJson(sendJSON, port);
        port.println();
        delay(50);
        ESP.restart();
        break;
      }

    default:
      {
        sendJSON.clear();
        sendJSON["status"] = "FAIL";
        sendJSON["error"] = "Unknown Function: " + Function;
        serializeJson(sendJSON, port);
        port.println();
        break;
      }
  }
}

// ==== STREAMING NO BLOQUEANTE DEL SENSOR DE VIBRACIÓN ====
void pollVibrationStream() {
  if (!vibrationStreamActive || streamPort == nullptr) return;

  uint32_t now = millis();
  if ((now - lastStreamMs) < streamIntervalMs) return;
  lastStreamMs = now;

  DevLab_HX0805C2::Activity activity;
  if (!sensor.readActivity(activity)) {
    readErrorCount++;
    if (readErrorCount >= MAX_READ_ERRORS) {
      vibrationStreamActive = false;
      sendJSON.clear();
      sendJSON["event"] = "disconnected";
      sendJSON["error"] = "I2C_READ_FAILED";
      serializeJson(sendJSON, *streamPort);
      streamPort->println();
    }
    return;
  }

  readErrorCount = 0;

  if (activity.active) sensor.ledOn();
  else sensor.ledOff();

  sendJSON.clear();
  sendJSON["event"] = "vibration";
  sendJSON["active"] = activity.active;
  sendJSON["contactClosed"] = activity.contactClosed;
  sendJSON["transitions"] = activity.transitions;
  sendJSON["overflow"] = activity.overflow;
  serializeJson(sendJSON, *streamPort);
  streamPort->println();
}

// ==== SETUP ====
void setup() {
  Serial.begin(115200);
  PagWeb.begin(115200, SERIAL_8N1, RX2_PIN, TX2_PIN);

  uint32_t startWait = millis();
  while (!Serial && (millis() - startWait < 1200)) {
    delay(10);
  }

  pinMode(RUN_BUTTON, INPUT_PULLDOWN);
  lastButtonReading = digitalRead(RUN_BUTTON);
  pinMode(SDA_PIN, INPUT_PULLUP);
  pinMode(SCL_PIN, INPUT_PULLUP);
  delay(10);

  bool i2cOk = initializeI2CBus();

  char addrHex[6];
  sprintf(addrHex, "0x%02X", SENSOR_ADDRESS);

  sendJSON.clear();
  sendJSON["i2c_bus"] = i2cOk ? "OK" : "not initialized";
  sendJSON["target_addr"] = addrHex;
  sendJSON["System"] = "Ready";
  sendJSON["Module"] = "HX0805-C2 Vibration Sensor DevLab";

  serializeJson(sendJSON, Serial);
  Serial.println();
  serializeJson(sendJSON, PagWeb);
  PagWeb.println();
}

// ==== LOOP ====
void loop() {
  // 1. Botonera física sin bloquear
  pollRunButton();

  // 2. Comandos JSON en ambos puertos sin bloquear
  pollSerialPort(Serial, usbBuffer);
  pollSerialPort(PagWeb, webBuffer);

  // 3. Stream periódico de actividad del HX0805-C2
  pollVibrationStream();
}