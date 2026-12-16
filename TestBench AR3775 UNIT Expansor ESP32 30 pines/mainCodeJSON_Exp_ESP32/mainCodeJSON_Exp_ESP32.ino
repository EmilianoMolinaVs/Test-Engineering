// ==== MAIN CODE JSON AR3775 Expansor ESP32 ====

// --- BIBLIOTECAS ---
#include <Wire.h>
#include <Adafruit_INA219.h>
#include <HardwareSerial.h>
#include <ArduinoJson.h>
#include "Adafruit_HUSB238.h"

// --- IDENTIFICACIÓN DEL MÓDULO ---
constexpr const char* MODULE_NAME = "ESP32 30-pin Expansion Board";

// ==== DECLARACIÓN DE GPIOS ====
#define RUN_BUTTON 2  // >> Botón de Arranque
#define RX2 D4        // >> GPIO15 como RX
#define TX2 D5        // >> GPIO19 como TX
#define I2C_SDA 6     // >> GPIO06 SDA de Bus I2C
#define I2C_SCL 7     // >> GPIO07 SCL de Bus I2C
#define RELAYCom 20   // >> GPIO de Control de Relevador de USBC a 5V
#define RELAYA 8      // >> Relevadores de Accionamiento de Fuente
#define RELAYB 9      // >> GPIO08 en Cortocircuito con el GPIO09
#define RELAY1 21     // >> Relevadores de Inversión de Polaridad
#define RELAY2 1      //
#define RELAY3 14     // >> Relevadores de Cortocircuito
#define RELAY4 0      //
#define RELAY11 D0    // >> Relevadores de switcheo de conectores
#define RELAY22 D1    //

// ==== DECLARACIÓN DE VARIABLES GLOBALES ====
// --- PARÁMETROS DE MEDICIÓN ---
constexpr float SHUNT_OFFSET_MV = 0.0f;  // Offset en vacío
constexpr float R_SHUNT = 0.05f;         // Resistencia Shunt = 50 mΩ
constexpr int CURRENT_SAMPLES = 10;
constexpr float CURRENT_MIN_A = 0.6f;
constexpr float CURRENT_MAX_A = 1.1f;

// ==== DECLARACIÓN DE OBJETOS ====
HardwareSerial PagWeb(1);  // UART2 hacia interfaz
Adafruit_HUSB238 husb238;
Adafruit_INA219 ina219_in(0x40);
Adafruit_INA219 ina219_out(0x41);
StaticJsonDocument<256> datosJSON;
StaticJsonDocument<256> enviarJSON;

// ============================================================================
// HELPERS DE SALIDA JSON
// ============================================================================

void emitJson(const JsonDocument& doc) {
  serializeJson(doc, Serial);
  Serial.println();
  serializeJson(doc, PagWeb);
  PagWeb.println();
}

void sendLog(const char* level, const char* msg) {
  enviarJSON.clear();
  enviarJSON["log"] = msg;
  enviarJSON["level"] = level;
  emitJson(enviarJSON);
}

void sendReady() {
  enviarJSON.clear();
  enviarJSON["System"] = "Ready";
  enviarJSON["Module"] = MODULE_NAME;
  emitJson(enviarJSON);
}

void sendCmdResponse(const char* cmd, const char* status, const char* detail = nullptr) {
  enviarJSON.clear();
  enviarJSON["cmd"] = cmd;
  enviarJSON["status"] = status;
  if (detail != nullptr) {
    enviarJSON["detail"] = detail;
  }
  emitJson(enviarJSON);
}

// ============================================================================
// HELPERS DE HARDWARE
// ============================================================================

void setSafetyRelaysOff() {
  digitalWrite(RELAY1, HIGH);
  digitalWrite(RELAY2, HIGH);
  digitalWrite(RELAY3, HIGH);
  digitalWrite(RELAY4, HIGH);
}

void initRelays() {
  pinMode(RELAYCom, OUTPUT);
  pinMode(RELAYA, OUTPUT);
  pinMode(RELAYB, OUTPUT);
  pinMode(RELAY1, OUTPUT);
  pinMode(RELAY2, OUTPUT);
  pinMode(RELAY3, OUTPUT);
  pinMode(RELAY4, OUTPUT);
  pinMode(RELAY11, OUTPUT);
  pinMode(RELAY22, OUTPUT);
  pinMode(RUN_BUTTON, INPUT_PULLDOWN);

  // Estado seguro inicial
  digitalWrite(RELAYCom, LOW);
  digitalWrite(RELAYA, LOW);
  digitalWrite(RELAYB, LOW);
  setSafetyRelaysOff();
  digitalWrite(RELAY11, HIGH);
  digitalWrite(RELAY22, HIGH);
}

float medirCorriente() {
  float shunt_mV = ina219_out.getShuntVoltage_mV() - SHUNT_OFFSET_MV;
  float shunt_V = shunt_mV / 1000.0f;
  return shunt_V / R_SHUNT;
}

void setHusbVoltage(const char* cmdName, HUSB238_PDSelection sel, const char* label) {
  if (husb238.isVoltageDetected(sel)) {
    husb238.selectPD(sel);
    husb238.requestPD();
    sendCmdResponse(cmdName, "OK", label);
  } else {
    sendCmdResponse(cmdName, "ERR", "UNAVAILABLE");
  }
}

void ejecutarLecturaCorriente() {
  digitalWrite(RELAYA, LOW);
  digitalWrite(RELAYB, LOW);
  delay(50);

  sendLog("info", "Lectura de corriente a la salida");

  float valueMax = 0.0f;

  for (int i = 0; i < CURRENT_SAMPLES; i++) {
    float valorActual = medirCorriente();

    enviarJSON.clear();
    enviarJSON["type"] = "sample";
    enviarJSON["index"] = i + 1;
    enviarJSON["current_A"] = serialized(String(valorActual, 3));
    emitJson(enviarJSON);

    if (valorActual > valueMax) {
      valueMax = valorActual;
    }
    delay(50);
  }

  const bool isOk = (fabs(valueMax) > CURRENT_MIN_A && fabs(valueMax) < CURRENT_MAX_A);

  enviarJSON.clear();
  enviarJSON["cmd"] = "Lectura";
  enviarJSON["status"] = isOk ? "OK" : "Fail";
  enviarJSON["meas"] = String(valueMax, 2) + " A";
  enviarJSON["nominal_A"] = serialized(String(valueMax, 3));
  emitJson(enviarJSON);
}

// ============================================================================
// DESPACHADOR DE COMANDOS JSON
// ============================================================================

void handleCommand(const String& rawJson) {
  if (rawJson.length() == 0) return;

  datosJSON.clear();
  DeserializationError error = deserializeJson(datosJSON, rawJson);

  if (error) {
    enviarJSON.clear();
    enviarJSON["level"] = "error";
    enviarJSON["log"] = "Error de JSON";
    enviarJSON["detail"] = error.c_str();
    emitJson(enviarJSON);
    return;
  }

  const char* funcPtr = datosJSON["Function"] | "";
  String Function(funcPtr);

  /*
    Comandos soportados:
    {"Function":"info"}
    {"Function":"Lectura"}
    {"Function":"Fuente ON"}
    {"Function":"Fuente OFF"}
    {"Function":"5V"}
    {"Function":"12V"}
    {"Function":"AAon"}
    {"Function":"AAoff"}
    {"Function":"BBon"}
    {"Function":"BBoff"}
  */

  int opc = 0;
  if (Function == "info") opc = 1;
  else if (Function == "Lectura") opc = 2;
  else if (Function == "Fuente ON") opc = 3;
  else if (Function == "Fuente OFF") opc = 4;
  else if (Function == "5V") opc = 5;
  else if (Function == "9V") opc = 6;
  else if (Function == "AAon") opc = 7;
  else if (Function == "AAoff") opc = 8;
  else if (Function = "BBon") opc = 9;
  else if (Function == "BBoff") opc = 10;

  switch (opc) {
    case 1:
      sendReady();
      break;

    case 2:
      ejecutarLecturaCorriente();
      break;

    case 3:
      digitalWrite(RELAYA, LOW);
      digitalWrite(RELAYB, LOW);
      sendCmdResponse("Fuente ON", "OK");
      break;

    case 4:
      digitalWrite(RELAYA, HIGH);
      digitalWrite(RELAYB, HIGH);
      sendCmdResponse("Fuente OFF", "OK");
      break;

    case 5:
      setHusbVoltage("5V", PD_SRC_5V, "SET 5V");
      break;

    case 6:
      setHusbVoltage("9V", PD_SRC_9V, "SET 9V");
      break;

    case 7:
      digitalWrite(RELAY11, LOW);
      sendCmdResponse("AAon", "OK");
      break;

    case 8:
      digitalWrite(RELAY11, HIGH);
      sendCmdResponse("AAoff", "OK");
      break;

    case 9:
      digitalWrite(RELAY22, LOW);
      sendCmdResponse("BBon", "OK");
      break;

    case 10:
      digitalWrite(RELAY22, HIGH);
      sendCmdResponse("BBoff", "OK");
      break;

    default:
      sendCmdResponse(Function.c_str(), "ERR", "UNKNOWN_FUNCTION");
      break;
  }
}

// ============================================================================
// SETUP & LOOP
// ============================================================================

void setup() {
  Serial.begin(115200);
  PagWeb.begin(115200, SERIAL_8N1, RX2, TX2);

  initRelays();
  Wire.begin(I2C_SDA, I2C_SCL);

  if (!husb238.begin(HUSB238_I2CADDR_DEFAULT, &Wire)) {
    sendLog("error", "Couldn't find HUSB238, check wiring");
  }

  if (!ina219_out.begin(&Wire)) {
    sendLog("warn", "Couldn't find INA219_OUT (0x41)");
  }

  sendReady();
}

void loop() {
  // Arranque por botonera física
  if (digitalRead(RUN_BUTTON) == HIGH) {
    delay(200);
    if (digitalRead(RUN_BUTTON) == LOW) {
      enviarJSON.clear();
      enviarJSON["Run"] = "OK";
      emitJson(enviarJSON);
    }
  }

  // Comandos desde Serial (USB)
  if (Serial.available()) {
    String raw = Serial.readStringUntil('\n');
    raw.trim();
    handleCommand(raw);
  }
  // Comandos desde PagWeb (UART2)
  else if (PagWeb.available()) {
    String raw = PagWeb.readStringUntil('\n');
    raw.trim();
    handleCommand(raw);
  }
  // Protección contra falso contacto
  else {
    setSafetyRelaysOff();
  }
}