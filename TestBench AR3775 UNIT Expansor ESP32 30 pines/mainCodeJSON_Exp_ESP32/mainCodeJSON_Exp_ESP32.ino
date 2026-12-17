/*
 * ============================================================================
 *  AR3775 - TestBench Expansor ESP32 (30 Pines) | Firmware Pulsar C6
 * ============================================================================
 *
 *  Descripción general:
 *  Firmware de control para el banco de pruebas de la tarjeta de expansión
 *  ESP32 de 30 pines (AR3775). Gestiona la alimentación USB-PD (HUSB238),
 *  el switcheo de conectores de prueba (USB-C, MiniUSB y Jack DC), los
 *  relevadores de protección y la medición de corriente con INA219.
 *  El módulo HUSB238 se debe conectar al conector JST del bus I2C en GPIO06 y GPIO7
 *  (se puede redireccionar por software), mientras que el cable JST de control de los
 *  relevadores montados en el arnés se conecta al JST D0 y D1 con alimentación de 5V. 
 *
 *  Comunicación:
 *  - Interfaces: UART0 (USB) y UART2 (PagWeb) a 115200 baudios.
 *  - Formato: NDJSON (un objeto JSON por línea terminado en '\n').
 *  - Botón físico (BTN_RUN): emite {"Run":"OK"} al soltar para iniciar prueba.
 *
 *  Comandos JSON admitidos:
 *  +-------------------------------+------------------------------------------+
 *  | Comando                       | Descripción                              |
 *  +-------------------------------+------------------------------------------+
 *  | {"Function":"info"}           | Devuelve nombre del módulo               |
 *  | {"Function":"Lectura"}        | Toma 10 muestras de corriente (INA219)   |
 *  | {"Function":"Fuente ON"}      | Enciende relevadores de fuente principal |
 *  | {"Function":"Fuente OFF"}     | Apaga relevadores de fuente principal    |
 *  | {"Function":"5V"}             | Solicita perfil USB-PD de 5V (HUSB238)   |
 *  | {"Function":"9V"}             | Solicita perfil USB-PD de 9V (HUSB238)   |
 *  | {"Function":"AAon"}           | Activa relevador de switcheo A           |
 *  | {"Function":"AAoff"}          | Desactiva relevador de switcheo A        |
 *  | {"Function":"BBon"}           | Activa relevador de switcheo B           |
 *  | {"Function":"BBoff"}          | Desactiva relevador de switcheo B        |
 *  +-------------------------------+------------------------------------------+
 * ============================================================================
 */

// --- LIBRARIES ---
#include <Wire.h>
#include <Adafruit_INA219.h>
#include <HardwareSerial.h>
#include <ArduinoJson.h>
#include "Adafruit_HUSB238.h"

// --- MODULE IDENTIFICATION ---
constexpr const char* MODULE_NAME = "ESP32 30-pin Expansion Board";

// --- COMMUNICATION & TIMING CONSTANTS ---
constexpr uint32_t SERIAL_BAUD     = 115200;
constexpr uint16_t BTN_DEBOUNCE_MS = 200;
constexpr uint16_t SAMPLE_DELAY_MS = 50;
constexpr uint8_t  INA219_IN_ADDR  = 0x40;
constexpr uint8_t  INA219_OUT_ADDR = 0x41;

// --- GPIO DEFINITIONS ---
#define BTN_RUN      2    // Physical start push-button
#define UART_WEB_RX  D4   // UART2 RX (GPIO15)
#define UART_WEB_TX  D5   // UART2 TX (GPIO19)
#define I2C_SDA      6    // I2C bus SDA (GPIO06)
#define I2C_SCL      7    // I2C bus SCL (GPIO07)

#define RLY_USBC_5V  20   // USB-C 5V rail control relay
#define RLY_PWR_A    8    // Main power supply relay A (shorted with GPIO09)
#define RLY_PWR_B    9    // Main power supply relay B
#define RLY_POL_1    21   // Reverse-polarity protection relay 1
#define RLY_POL_2    1    // Reverse-polarity protection relay 2
#define RLY_SHORT_1  14   // Short-circuit test relay 1
#define RLY_SHORT_2  0    // Short-circuit test relay 2
#define RLY_SW_A     D0   // Connector routing switch relay A (AAon/AAoff)
#define RLY_SW_B     D1   // Connector routing switch relay B (BBon/BBoff)

// --- MEASUREMENT PARAMETERS ---
constexpr float SHUNT_OFFSET_MV = 0.0f;   // Zero-load shunt offset (mV)
constexpr float SHUNT_OHMS      = 0.05f;  // Shunt resistor value (50 mOhm)
constexpr int   CURRENT_SAMPLES = 10;     // Number of INA219 samples per reading
constexpr float CURRENT_MIN_A   = 0.6f;   // Lower pass threshold (A)
constexpr float CURRENT_MAX_A   = 1.1f;   // Upper pass threshold (A)

// --- COMMAND IDENTIFIERS ---
enum CmdId {
  CMD_UNKNOWN = 0,
  CMD_INFO,
  CMD_READ_CURRENT,
  CMD_PWR_ON,
  CMD_PWR_OFF,
  CMD_PD_5V,
  CMD_PD_9V,
  CMD_SW_A_ON,
  CMD_SW_A_OFF,
  CMD_SW_B_ON,
  CMD_SW_B_OFF
};

// --- GLOBAL OBJECTS ---
HardwareSerial WebUart(1);  // UART2 interface to web frontend
Adafruit_HUSB238 husb238;
Adafruit_INA219 ina219In(INA219_IN_ADDR);
Adafruit_INA219 ina219Out(INA219_OUT_ADDR);

StaticJsonDocument<256> rxDoc;
StaticJsonDocument<256> txDoc;

// ============================================================================
// JSON OUTPUT HELPERS
// ============================================================================

// Sends a JSON document as a single newline-delimited frame on both UARTs
void emitJson(const JsonDocument& doc) {
  serializeJson(doc, Serial);
  Serial.println();
  serializeJson(doc, WebUart);
  WebUart.println();
}

// Emits a structured log message ("info", "warn", "error")
void sendLog(const char* level, const char* msg) {
  txDoc.clear();
  txDoc["log"] = msg;
  txDoc["level"] = level;
  emitJson(txDoc);
}

// Emits the handshake payload required by the frontend firmware validator
void sendReady() {
  txDoc.clear();
  txDoc["System"] = "Ready";
  txDoc["Module"] = MODULE_NAME;
  emitJson(txDoc);
}

// Emits a standardized command acknowledgment
void sendCmdResponse(const char* cmd, const char* status, const char* detail = nullptr) {
  txDoc.clear();
  txDoc["cmd"] = cmd;
  txDoc["status"] = status;
  if (detail != nullptr) {
    txDoc["detail"] = detail;
  }
  emitJson(txDoc);
}

// ============================================================================
// HARDWARE HELPERS
// ============================================================================

// Keeps reverse-polarity and short-circuit relays disengaged (active-LOW)
void setSafetyRelaysOff() {
  digitalWrite(RLY_POL_1, HIGH);
  digitalWrite(RLY_POL_2, HIGH);
  digitalWrite(RLY_SHORT_1, HIGH);
  digitalWrite(RLY_SHORT_2, HIGH);
}

// Configures GPIOs and places all relays into their initial startup state
void initRelays() {
  pinMode(RLY_USBC_5V, OUTPUT);
  pinMode(RLY_PWR_A, OUTPUT);
  pinMode(RLY_PWR_B, OUTPUT);
  pinMode(RLY_POL_1, OUTPUT);
  pinMode(RLY_POL_2, OUTPUT);
  pinMode(RLY_SHORT_1, OUTPUT);
  pinMode(RLY_SHORT_2, OUTPUT);
  pinMode(RLY_SW_A, OUTPUT);
  pinMode(RLY_SW_B, OUTPUT);
  pinMode(BTN_RUN, INPUT_PULLDOWN);

  // Initial pin states
  digitalWrite(RLY_USBC_5V, LOW);
  digitalWrite(RLY_PWR_A, LOW);
  digitalWrite(RLY_PWR_B, LOW);
  setSafetyRelaysOff();
  digitalWrite(RLY_SW_A, HIGH);
  digitalWrite(RLY_SW_B, HIGH);
}

// Reads instantaneous output current (A) from INA219 shunt voltage
float readOutputCurrentA() {
  float shunt_mV = ina219Out.getShuntVoltage_mV() - SHUNT_OFFSET_MV;
  float shunt_V = shunt_mV / 1000.0f;
  return shunt_V / SHUNT_OHMS;
}

// Requests a USB Power Delivery profile from the HUSB238 sink controller
void setHusbVoltage(const char* cmdName, HUSB238_PDSelection sel, const char* label) {
  if (husb238.isVoltageDetected(sel)) {
    husb238.selectPD(sel);
    husb238.requestPD();
    sendCmdResponse(cmdName, "OK", label);
  } else {
    sendCmdResponse(cmdName, "ERR", "UNAVAILABLE");
  }
}

// Captures peak output current over CURRENT_SAMPLES iterations and reports result
void runCurrentMeasurement() {
  digitalWrite(RLY_PWR_A, LOW);
  digitalWrite(RLY_PWR_B, LOW);
  delay(SAMPLE_DELAY_MS);

  sendLog("info", "Measuring output current");

  float peakCurrentA = 0.0f;

  for (int i = 0; i < CURRENT_SAMPLES; i++) {
    float sampleA = readOutputCurrentA();

    txDoc.clear();
    txDoc["type"] = "sample";
    txDoc["index"] = i + 1;
    txDoc["current_A"] = serialized(String(sampleA, 3));
    emitJson(txDoc);

    if (sampleA > peakCurrentA) {
      peakCurrentA = sampleA;
    }
    delay(SAMPLE_DELAY_MS);
  }

  const bool isOk = (fabs(peakCurrentA) > CURRENT_MIN_A && fabs(peakCurrentA) < CURRENT_MAX_A);

  txDoc.clear();
  txDoc["cmd"] = "Lectura";
  txDoc["status"] = isOk ? "OK" : "Fail";
  txDoc["meas"] = String(peakCurrentA, 2) + " A";
  txDoc["nominal_A"] = serialized(String(peakCurrentA, 3));
  emitJson(txDoc);
}

// ============================================================================
// JSON COMMAND DISPATCHER
// ============================================================================

CmdId parseCommand(const String& fn) {
  if (fn == "info")       return CMD_INFO;
  if (fn == "Lectura")    return CMD_READ_CURRENT;
  if (fn == "Fuente ON")  return CMD_PWR_ON;
  if (fn == "Fuente OFF") return CMD_PWR_OFF;
  if (fn == "5V")         return CMD_PD_5V;
  if (fn == "9V")         return CMD_PD_9V;
  if (fn == "AAon")       return CMD_SW_A_ON;
  if (fn == "AAoff")      return CMD_SW_A_OFF;
  if (fn == "BBon")       return CMD_SW_B_ON;
  if (fn == "BBoff")      return CMD_SW_B_OFF;
  return CMD_UNKNOWN;
}

void handleCommand(const String& rawJson) {
  if (rawJson.length() == 0) return;

  rxDoc.clear();
  DeserializationError error = deserializeJson(rxDoc, rawJson);

  if (error) {
    txDoc.clear();
    txDoc["level"] = "error";
    txDoc["log"] = "JSON parse error";
    txDoc["detail"] = error.c_str();
    emitJson(txDoc);
    return;
  }

  const char* funcPtr = rxDoc["Function"] | "";
  String fn(funcPtr);

  switch (parseCommand(fn)) {
    case CMD_INFO:
      sendReady();
      break;

    case CMD_READ_CURRENT:
      runCurrentMeasurement();
      break;

    case CMD_PWR_ON:
      digitalWrite(RLY_PWR_A, LOW);
      digitalWrite(RLY_PWR_B, LOW);
      sendCmdResponse("Fuente ON", "OK");
      break;

    case CMD_PWR_OFF:
      digitalWrite(RLY_PWR_A, HIGH);
      digitalWrite(RLY_PWR_B, HIGH);
      sendCmdResponse("Fuente OFF", "OK");
      break;

    case CMD_PD_5V:
      setHusbVoltage("5V", PD_SRC_5V, "SET 5V");
      break;

    case CMD_PD_9V:
      setHusbVoltage("9V", PD_SRC_9V, "SET 9V");
      break;

    case CMD_SW_A_ON:
      digitalWrite(RLY_SW_A, LOW);
      sendCmdResponse("AAon", "OK");
      break;

    case CMD_SW_A_OFF:
      digitalWrite(RLY_SW_A, HIGH);
      sendCmdResponse("AAoff", "OK");
      break;

    case CMD_SW_B_ON:
      digitalWrite(RLY_SW_B, LOW);
      sendCmdResponse("BBon", "OK");
      break;

    case CMD_SW_B_OFF:
      digitalWrite(RLY_SW_B, HIGH);
      sendCmdResponse("BBoff", "OK");
      break;

    default:
      sendCmdResponse(fn.c_str(), "ERR", "UNKNOWN_FUNCTION");
      break;
  }
}

// ============================================================================
// SETUP & LOOP
// ============================================================================

void setup() {
  Serial.begin(SERIAL_BAUD);
  WebUart.begin(SERIAL_BAUD, SERIAL_8N1, UART_WEB_RX, UART_WEB_TX);

  initRelays();
  Wire.begin(I2C_SDA, I2C_SCL);

  if (!husb238.begin(HUSB238_I2CADDR_DEFAULT, &Wire)) {
    sendLog("error", "HUSB238 not found, check I2C wiring");
  }

  if (!ina219Out.begin(&Wire)) {
    sendLog("warn", "INA219 output sensor (0x41) not found");
  }

  sendReady();
}

void loop() {
  // Trigger test sequence on physical button release
  if (digitalRead(BTN_RUN) == HIGH) {
    delay(BTN_DEBOUNCE_MS);
    if (digitalRead(BTN_RUN) == LOW) {
      txDoc.clear();
      txDoc["Run"] = "OK";
      emitJson(txDoc);
    }
  }

  // Handle incoming commands from USB Serial
  if (Serial.available()) {
    String raw = Serial.readStringUntil('\n');
    raw.trim();
    handleCommand(raw);
  }
  // Handle incoming commands from UART2 (Web interface)
  else if (WebUart.available()) {
    String raw = WebUart.readStringUntil('\n');
    raw.trim();
    handleCommand(raw);
  }
  // Keep safety relays disengaged while idle
  else {
    setSafetyRelaysOff();
  }
}