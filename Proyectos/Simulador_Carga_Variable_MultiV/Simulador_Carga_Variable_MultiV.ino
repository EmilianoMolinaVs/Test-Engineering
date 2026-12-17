/*
 * ============================================================================
 *  Simulador de Carga Variable | Firmware Pulsar C6 (NDJSON)
 * ============================================================================
 *
 *  Descripción general:
 *  Firmware simulador de carga electrónica variable para pruebas de banco.
 *  Responde con mediciones secuenciales de voltaje, corriente y potencia en
 *  formato "V;I;P" y soporta el handshake de validación de firmware estándar
 *  del TestBench ({"System":"Ready","Module":"..."}).
 *
 *  Comunicación:
 *  - Interfaz: UART0 (USB) a 115200 baudios.
 *  - Formato: NDJSON (un objeto JSON por línea terminado en '\n').
 *
 *  Comandos JSON admitidos:
 *  +---------------------------------------------------+--------------------------------------------+
 *  | Comando                                           | Descripción                                |
 *  +---------------------------------------------------+--------------------------------------------+
 *  | {"Function":"info"} o {"Funcion":"info"}          | Devuelve clave de validación Ready/Module  |
 *  | {"Funcion":"DYN","Config":{...},"Start":"CFG_ON"} | Confirma configuración dinámica simulada   |
 *  | {"Funcion":"Other","Start":"CFG_ON"}              | Confirma encendido de carga simulada       |
 *  | {"Funcion":"Other","Start":"Read"}                | Entrega medición cíclica "V;I;P"           |
 *  | {"Funcion":"Other","Start":"CFG_OFF"}             | Apaga carga y reinicia índices a 0         |
 *  +---------------------------------------------------+--------------------------------------------+
 * ============================================================================
 */

// --- LIBRARIES ---
#include <ArduinoJson.h>

// --- MODULE IDENTIFICATION ---
// Must match the expectedModule value configured in useFirmwareValidator
constexpr const char* MODULE_NAME = "Variable Load Simulator";

// --- COMMUNICATION CONSTANTS ---
constexpr uint32_t SERIAL_BAUD = 115200;

// --- SIMULATED MEASUREMENT PROFILES ---
constexpr float SIM_VOLTAGES[] = { 4.5f, 4.5f, 13.0f };
constexpr float SIM_CURRENTS[] = { 0.7f, 0.7f, 0.7f };

constexpr size_t VOLT_COUNT = sizeof(SIM_VOLTAGES) / sizeof(SIM_VOLTAGES[0]);
constexpr size_t CURR_COUNT = sizeof(SIM_CURRENTS) / sizeof(SIM_CURRENTS[0]);

// --- RUNTIME STATE ---
size_t voltageIndex = 0;
size_t currentIndex = 0;

// --- JSON BUFFERS ---
// 512 bytes prevents NoMemory errors on nested DYN Config payloads
StaticJsonDocument<512> rxDoc;
StaticJsonDocument<256> txDoc;

// ============================================================================
// UTILITY & JSON OUTPUT HELPERS
// ============================================================================

// Generates a random float within [minVal, maxVal] (available for optional jitter)
float randomFloat(float minVal, float maxVal) {
  return minVal + (random(0, 10000) / 10000.0f) * (maxVal - minVal);
}

// Sends a JSON document as a single newline-delimited frame over USB Serial
void emitJson(const JsonDocument& doc) {
  serializeJson(doc, Serial);
  Serial.println();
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

// Emits the next sequential simulated measurement in "V;I;P" format
void sendSimulatedMeasurement() {
  const float voltage = SIM_VOLTAGES[voltageIndex];
  voltageIndex = (voltageIndex + 1) % VOLT_COUNT;

  const float current = SIM_CURRENTS[currentIndex];
  currentIndex = (currentIndex + 1) % CURR_COUNT;

  const float power = voltage * current;

  const String reading = String(voltage, 2) + ";" + String(current, 2) + ";" + String(power, 2);

  txDoc.clear();
  txDoc["medicion"] = reading;
  emitJson(txDoc);
}

// ============================================================================
// JSON COMMAND DISPATCHER
// ============================================================================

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

  // Support both "Function" (useFirmwareValidator) and "Funcion" (load protocol)
  const String funcEn = rxDoc["Function"] | "";
  const String funcEs = rxDoc["Funcion"] | "";
  const String start = rxDoc["Start"] | "";

  // Firmware validation handshake
  if (funcEn == "info" || funcEs == "info") {
    sendReady();
    return;
  }

  // Simulated variable load commands
  if (funcEs == "Other" && start == "Read") {
    sendSimulatedMeasurement();
  } else if (funcEs == "DYN" && start == "CFG_ON") {
    sendCmdResponse("DYN", "OK", "CFG_ON");
  } else if (funcEs == "Other" && start == "CFG_ON") {
    sendCmdResponse("Other", "OK", "CFG_ON");
  } else if (funcEs == "Other" && start == "CFG_OFF") {
    voltageIndex = 0;
    currentIndex = 0;
    sendCmdResponse("Other", "OK", "CFG_OFF");
  } else {
    const char* unknownKey = funcEs.length() > 0 ? funcEs.c_str() : funcEn.c_str();
    sendCmdResponse(unknownKey, "ERR", "UNKNOWN_COMMAND");
  }
}

// ============================================================================
// SETUP & LOOP
// ============================================================================

void setup() {
  Serial.begin(SERIAL_BAUD);
  sendReady();
}

void loop() {
  if (Serial.available()) {
    String raw = Serial.readStringUntil('\n');
    raw.trim();
    handleCommand(raw);
  }
}