/*
Maincode test ue0164 LDR GT36537 con menu de interacción con PY32f003xx
Desarrollado para Esp32c6 (Lectura serial no bloqueante y 100% JSON)
*/

#include <Wire.h>
#include <ArduinoJson.h>
#include <HardwareSerial.h>
#include <DevLab_GT365xx.h>

// ==== DECLARACIÓN DE GPIOS ====
#define RUN_BUTTON 2   // >> Botón de arranque
#define RX2_PIN 15     // >> GPIO como RXD (D4)
#define TX2_PIN 19     // >> GPIO como TXD (D5)
#define I2C_SDA 6      // >> PIN SDA de I2C (QWIIC)
#define I2C_SCL 7      // >> PIN SCL de I2C (QWIIC)
#define POWER_USBC 20  // >> GPIO de Accionamiento de Rele de Alimentación (D6)

// ==== REGISTROS DE MANIPULACIÓN ====
#define CMD_RELAY_OFF 0xA0
#define CMD_RELAY_ON 0xA1
#define CMD_ADC_PA0_12BIT 0x59
#define CMD_ADC_PA1_12BIT 0xDB
#define ADDR_LDR 0x26

// ==== DECLARACIÓN DE VARIABLES GLOBALES ====
#define WIRE Wire
#define I2C_FREQ 100000  // 100 kHz BUS I2C (más estable con relevador/pogo pins)
uint8_t found_devices[128];
uint8_t device_count = 0;
#define DEVICE_DELAY 15
constexpr uint32_t MIN_COMMAND_INTERVAL_MS = 25;
uint32_t last_i2c_command_time = 0;
bool i2c_command_sent = false;
bool i2c_safe_mode = false;
bool i2c_initialized = false;
const int threshold_light = 2800;

// Buffers independientes no bloqueantes para cada puerto serial
String usbBuffer = "";
String webBuffer = "";

// Control de debounce no bloqueante para RUN_BUTTON
bool lastButtonReading = LOW;
bool buttonPressed = false;
uint32_t lastDebounceTime = 0;
constexpr uint32_t DEBOUNCE_MS = 60;

// ==== CREACIÓN DE OBJETOS ====
HardwareSerial PagWeb(1);  // UART1 en PULSAR para PagWeb
StaticJsonDocument<1024> receiveJSON;
StaticJsonDocument<1024> sendJSON;

// ==== PROTOTIPOS ====
uint8_t transmitCommandByte(uint8_t address, uint8_t command);
bool sendCommand(uint8_t address, uint8_t command);
uint8_t parseHex(Stream& port, String hex_str);
void processJsonLine(Stream& port, const String& line);
void processCommand(Stream& port, String cmd);
void scanDevices(Stream& port);
void relayOn(Stream& port, String cmd);
void relayOff(Stream& port, String cmd);
void readADCCommand(Stream& port, String cmd, bool adc1);

// ==== UTILIDAD DE DEBUG EN JSON (ENVÍA A AMBOS PUERTOS) ====
void serialDebug(const String& str) {
  StaticJsonDocument<256> doc;
  doc["debug"] = str;
  serializeJson(doc, Serial);
  Serial.println();
  serializeJson(doc, PagWeb);
  PagWeb.println();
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
  pinMode(I2C_SDA, INPUT_PULLUP);
  pinMode(I2C_SCL, INPUT_PULLUP);
  delay(2);

  if (!waitForPinHigh(I2C_SCL, 20000)) return false;

  for (uint8_t pulse = 0; pulse < 18 && !digitalRead(I2C_SDA); pulse++) {
    digitalWrite(I2C_SCL, LOW);
    pinMode(I2C_SCL, OUTPUT);
    delayMicroseconds(5);
    pinMode(I2C_SCL, INPUT_PULLUP);
    if (!waitForPinHigh(I2C_SCL, 2000)) return false;
    delayMicroseconds(5);
  }

  digitalWrite(I2C_SCL, LOW);
  pinMode(I2C_SCL, OUTPUT);
  digitalWrite(I2C_SDA, LOW);
  pinMode(I2C_SDA, OUTPUT);
  delayMicroseconds(5);
  pinMode(I2C_SCL, INPUT_PULLUP);
  if (!waitForPinHigh(I2C_SCL, 2000)) {
    pinMode(I2C_SDA, INPUT_PULLUP);
    return false;
  }
  delayMicroseconds(5);
  pinMode(I2C_SDA, INPUT_PULLUP);
  delayMicroseconds(5);

  return digitalRead(I2C_SDA) && digitalRead(I2C_SCL);
}

bool initializeI2CBus(bool verbose) {
  if (i2c_initialized) {
    WIRE.end();
    i2c_initialized = false;
    delay(2);
  }

  bool was_blocked = !digitalRead(I2C_SDA) || !digitalRead(I2C_SCL);
  if (!clearI2CBus()) {
    i2c_safe_mode = true;
    if (verbose) serialDebug("[ERROR] Could not release the I2C bus");
    return false;
  }

  WIRE.begin(I2C_SDA, I2C_SCL);
  WIRE.setClock(I2C_FREQ);
  WIRE.setTimeout(50);

  i2c_initialized = true;
  i2c_safe_mode = false;
  i2c_command_sent = false;

  if (verbose) {
    serialDebug(was_blocked ? "[OK] Bus I2C recuperado e inicializado" : "[OK] I2C inicializado");
  }
  return true;
}

// ==== LECTURA NO BLOQUEANTE POR PUERTO ====
void pollSerialPort(Stream& port, String& buffer) {
  while (port.available() > 0) {
    char c = (char)port.read();
    if (c == '\r') continue;  // Ignora retorno de carro para evitar EmptyInput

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
        buffer = "";  // Limpia si entra ruido largo sin salto de línea
      }
    }
  }
}

// ==== SETUP ====
void setup() {
  Serial.begin(115200);
  PagWeb.begin(115200, SERIAL_8N1, RX2_PIN, TX2_PIN);

  // Espera breve a que USB-CDC enumere sin bloquear si no hay PC en USB
  uint32_t startWait = millis();
  while (!Serial && (millis() - startWait < 1200)) {
    delay(10);
  }

  pinMode(I2C_SDA, INPUT_PULLUP);
  pinMode(I2C_SCL, INPUT_PULLUP);
  pinMode(POWER_USBC, OUTPUT);
  pinMode(RUN_BUTTON, INPUT_PULLDOWN);
  digitalWrite(POWER_USBC, LOW);
  delay(200);

  // Mensaje de inicio en JSON hacia ambos puertos
  sendJSON.clear();
  sendJSON["System"] = "Ready";
  sendJSON["Module"] = "UE0164 LDR + PY32F003 DevLab";
  serializeJson(sendJSON, Serial);
  Serial.println();
  serializeJson(sendJSON, PagWeb);
  PagWeb.println();

  if (!initializeI2CBus(true)) {
    serialDebug("[SAFE MODE] Use 'recover' to retry connection with i2c bus");
  }
}

// ==== LOOP ====
void loop() {
  // 1. Lectura no bloqueante del botón físico (dispara al soltar)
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
      serialDebug("Arranque por botonera");
      sendJSON.clear();
      sendJSON["Run"] = "OK";
      serializeJson(sendJSON, Serial);
      Serial.println();
      serializeJson(sendJSON, PagWeb);
      PagWeb.println();
    }
  }

  // 2. Atender ambos puertos independientemente (sin bloqueos ni inanición)
  pollSerialPort(Serial, usbBuffer);
  pollSerialPort(PagWeb, webBuffer);
}

// ═══════════════════════════════════════════════════════════
//             PARSEO DE JSON ENTRANTE
// ═══════════════════════════════════════════════════════════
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
  String targetAddr = receiveJSON["Address"] | "0x26";

  if (Function == "ping") {
    sendJSON.clear();
    sendJSON["ping"] = "pong";
    serializeJson(sendJSON, port);
    port.println();
  } else if (Function == "scan") {
    processCommand(port, "scan");
  } else if (Function == "onBlink") {
    processCommand(port, "on " + targetAddr);
  } else if (Function == "offBlink") {
    processCommand(port, "off " + targetAddr);
  } else if (Function == "readSensor") {
    processCommand(port, "adc0 " + targetAddr);
  } else if (Function == "powerON") {
    digitalWrite(POWER_USBC, HIGH);
    sendJSON.clear();
    sendJSON["power"] = "ON";
    serializeJson(sendJSON, port);
    port.println();
  } else if (Function == "powerOFF") {
    digitalWrite(POWER_USBC, LOW);
    sendJSON.clear();
    sendJSON["power"] = "OFF";
    serializeJson(sendJSON, port);
    port.println();
  } else if (Function == "restart") {
    // Reinicio suave: restaura hardware e I2C sin tumbar el puerto COM USB
    digitalWrite(POWER_USBC, LOW);
    bool i2cOk = initializeI2CBus(false);
    sendJSON.clear();
    sendJSON["restart"] = i2cOk ? "OK" : "FAIL";
    serializeJson(sendJSON, port);
    port.println();
  } else if (Function == "hardRestart") {
    sendJSON.clear();
    sendJSON["hardRestart"] = "OK";
    serializeJson(sendJSON, port);
    port.println();
    delay(50);
    ESP.restart();
  } else if (Function == "recover") {
    bool ok = initializeI2CBus(true);
    sendJSON.clear();
    sendJSON["recover"] = ok ? "OK" : "FAIL";
    serializeJson(sendJSON, port);
    port.println();
  } else {
    sendJSON.clear();
    sendJSON["status"] = "FAIL";
    sendJSON["error"] = "Unknown Function: " + Function;
    serializeJson(sendJSON, port);
    port.println();
  }
}

// ═══════════════════════════════════════════════════════════
//             PROCESAMIENTO DE COMANDOS
// ═══════════════════════════════════════════════════════════
void processCommand(Stream& port, String cmd) {
  if (cmd == "scan" || cmd == "s") {
    scanDevices(port);
  } else if (cmd.startsWith("on ")) {
    relayOn(port, cmd);
  } else if (cmd.startsWith("off ")) {
    relayOff(port, cmd);
  } else if (cmd.startsWith("adc0 ")) {
    readADCCommand(port, cmd, false);
  } else if (cmd.startsWith("adc1 ")) {
    readADCCommand(port, cmd, true);
  } else if (cmd == "recover") {
    initializeI2CBus(true);
  } else {
    sendJSON.clear();
    sendJSON["status"] = "FAIL";
    sendJSON["error"] = "Comando desconocido";
    serializeJson(sendJSON, port);
    port.println();
  }
}

// ═══════════════════════════════════════════════════════════
//             FUNCIONES PRINCIPALES
// ═══════════════════════════════════════════════════════════
void scanDevices(Stream& port) {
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
  WIRE.setTimeout(50);

  JsonArray devicesArray = sendJSON.createNestedArray("devices");

  for (uint8_t addr = 0x08; addr <= 0x77; addr++) {
    WIRE.beginTransmission(addr);
    if (WIRE.endTransmission() == 0) {
      found_devices[device_count++] = addr;

      if (addr == ADDR_LDR) {
        target_found = true;
      }

      char hexStr[5];
      sprintf(hexStr, "0x%02X", addr);
      devicesArray.add(hexStr);

      delay(DEVICE_DELAY);
    }
  }

  if (target_found) {
    sendJSON["scan"] = "OK";
    sendJSON["Result"] = "OK";
  } else {
    sendJSON["scan"] = "FAIL";
    sendJSON["error"] = "0x26_NOT_FOUND";
  }

  sendJSON["count"] = device_count;
  serializeJson(sendJSON, port);
  port.println();
}

void relayOn(Stream& port, String cmd) {
  sendJSON.clear();
  uint8_t address = parseHex(port, cmd.substring(3));
  if (address == 0) return;

  char hexStr[5];
  sprintf(hexStr, "0x%02X", address);

  sendJSON["action"] = "ON";
  sendJSON["addr"] = hexStr;
  sendJSON["blink"] = sendCommand(address, CMD_RELAY_ON) ? "OK" : "FAIL";

  serializeJson(sendJSON, port);
  port.println();
}

void relayOff(Stream& port, String cmd) {
  sendJSON.clear();
  uint8_t address = parseHex(port, cmd.substring(4));
  if (address == 0) return;

  char hexStr[5];
  sprintf(hexStr, "0x%02X", address);

  sendJSON["action"] = "OFF";
  sendJSON["addr"] = hexStr;
  sendJSON["blink"] = sendCommand(address, CMD_RELAY_OFF) ? "OK" : "FAIL";

  serializeJson(sendJSON, port);
  port.println();
}

void readADCCommand(Stream& port, String cmd, bool adc1) {
  sendJSON.clear();

  if (i2c_safe_mode) {
    sendJSON["adc"] = "FAIL";
    sendJSON["error"] = "SAFE_MODE";
    serializeJson(sendJSON, port);
    port.println();
    return;
  }

  uint8_t address = parseHex(port, cmd.substring(5));
  if (address == 0) return;

  char hexStr[5];
  sprintf(hexStr, "0x%02X", address);

  uint8_t adc_command = adc1 ? CMD_ADC_PA1_12BIT : CMD_ADC_PA0_12BIT;

  sendJSON["channel"] = adc1 ? 1 : 0;
  sendJSON["addr"] = hexStr;

  if (transmitCommandByte(address, adc_command) == 0) {
    delay(10);
    WIRE.setTimeout(100);
    if (WIRE.requestFrom(address, (uint8_t)2) == 2) {
      uint8_t hsb = WIRE.read();
      uint8_t lsb = WIRE.read();
      uint16_t adc_value = ((uint16_t)(hsb & 0x0F) << 8) | lsb;

      sendJSON["adc"] = "OK";
      sendJSON["value"] = adc_value;
      sendJSON["state"] = (adc_value < threshold_light) ? "light" : "dark";

      serializeJson(sendJSON, port);
      port.println();
      return;
    }
    while (WIRE.available()) WIRE.read();
  }

  sendJSON["adc"] = "FAIL";
  serializeJson(sendJSON, port);
  port.println();
}

// ═══════════════════════════════════════════════════════════
//             UTILIDADES I2C
// ═══════════════════════════════════════════════════════════
uint8_t transmitCommandByte(uint8_t address, uint8_t command) {
  if (i2c_command_sent) {
    uint32_t elapsed = millis() - last_i2c_command_time;
    if (elapsed < MIN_COMMAND_INTERVAL_MS) delay(MIN_COMMAND_INTERVAL_MS - elapsed);
  }
  WIRE.beginTransmission(address);
  WIRE.write(command);
  uint8_t error = WIRE.endTransmission();
  last_i2c_command_time = millis();
  i2c_command_sent = true;
  return error;
}

bool sendCommand(uint8_t address, uint8_t command) {
  if (transmitCommandByte(address, command) != 0) return false;
  delay(20);
  WIRE.setTimeout(100);
  if (WIRE.requestFrom(address, (uint8_t)1) == 1) {
    WIRE.read();
    return true;
  }
  return false;
}

uint8_t parseHex(Stream& port, String hex_str) {
  hex_str.trim();
  char* endptr;
  long addr = strtol(hex_str.c_str(), &endptr, 16);
  if (*endptr != '\0' || addr < 0x08 || addr > 0x77) {
    sendJSON.clear();
    sendJSON["status"] = "ERROR";
    sendJSON["msg"] = "Invalid I2C address";
    serializeJson(sendJSON, port);
    port.println();
    return 0;
  }
  return (uint8_t)addr;
}