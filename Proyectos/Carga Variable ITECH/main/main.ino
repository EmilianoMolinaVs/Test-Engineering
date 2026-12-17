/*
- ============================================================================
- FIRMWARE: PUENTE MODBUS / SCPI ITECH LOAD - PULSAR C6
- ============================================================================
-
- DESCRIPCIÓN:
- Este firmware actúa como puente de comunicación entre una tarjeta Pulsar C6
- y cargas variables ITECH. Permite controlar modos de operación específicos:
- - Dinámico (DYN): Alterna entre dos valores de corriente en intervalos
- - Lista (LIST): Ejecuta una secuencia de pasos de corriente programados
- - Validación (info): Responde con la clave estándar de validación de firmware
-
- CONEXIONES:
- - USB (Serial Nativo) <-> PC (Control del firmware)
- - GPIO 4 (RX1/DB9) <-> Carga ITECH
- - GPIO 5 (TX1/DB9) <-> Carga ITECH
- - Baudrate: 9600 bps (ambas comunicaciones)
-
- COMANDOS JSON ADMITIDOS:
- - {"Function":"info"} o {"Funcion":"info"} -> {"System":"Ready","Module":"..."}
- - {"Funcion":"ping"}                       -> {"debug":"ping - pong"}
- - {"Funcion":"LIST"|"DYN","Config":{...}}  -> Configura modo y confirma
- - {"Funcion":"Other","Start":"Read"}       -> {"medicion":"V;I;P"}
- - {"Funcion":"Other","Start":"CFG_ON"}     -> Activa carga / ejecuta lista
- - {"Funcion":"Other","Start":"CFG_OFF"}    -> Desactiva carga y limpia modos
-
- FLUJO GENERAL:
- PC envía JSON -> Pulsar procesa -> Configura carga ITECH -> Entrega respuesta JSON
-
- ============================================================================
 */

#include <Arduino.h>
#include <HardwareSerial.h>
#include <ArduinoJson.h>

// ============================================================================
// IDENTIFICACIÓN DEL MÓDULO (VALIDACIÓN DE FIRMWARE)
// ============================================================================
// Debe coincidir con EXPECTED_MODULE configurado en el frontend para la carga
constexpr const char* MODULE_NAME = "Variable Load ITECH";

// ============================================================================
// CONFIGURACIÓN DE PINES UART PARA CARGA ITECH
// ============================================================================
#define RX1 4  // GPIO 4: Pin de recepción desde carga ITECH
#define TX1 5  // GPIO 5: Pin de transmisión hacia carga ITECH

// Crear instancia de Serial adicional para comunicación con ITECH (UART1)
HardwareSerial ITECH(1);

// ============================================================================
// VARIABLES PARA MODO LIST (LISTA DE PASOS)
// ============================================================================
// Estructura que almacena cada paso: corriente y duración
struct Step {
  float current;   // Valor de corriente a aplicar
  float duration;  // Duración en segundos
};

Step softwareList[30];     // Array con máximo 30 pasos
int totalSteps = 0;        // Contador de pasos a ejecutar
bool isListReady = false;  // Bandera: ¿está la lista lista para ejecutar?

// ============================================================================
// VARIABLES PARA MODO DINÁMICO (ALTERNANCIA DE CORRIENTE)
// ============================================================================
float dynA, dynB;                  // Valores de corriente A y B
unsigned long dynTimeA, dynTimeB;  // Duración en ms para cada estado
unsigned long lastDynMillis = 0;   // Marca de tiempo anterior
bool dynState = false;             // Estado actual (false=A, true=B)
bool runDynamic = false;           // Bandera: ¿está el modo dinámico activo?

int numSamples = 1;  // Número de muestras para medición

// ============================================================================
// FUNCIÓN: sendReady()
// ============================================================================
// PROPÓSITO:
// Emite la trama JSON de validación de firmware esperada por el TestBench.
// Respuesta: {"System":"Ready","Module":"Variable Load ITECH"}
// ============================================================================
void sendReady() {
  StaticJsonDocument<128> res;
  res["System"] = "Ready";
  res["Module"] = MODULE_NAME;
  serializeJson(res, Serial);
  Serial.println();
}

// ============================================================================
// FUNCIÓN: sendSCPI()
// ============================================================================
// PROPÓSITO:
// Envía comandos SCPI (Standard Commands for Programmable Instruments) a la
// carga ITECH por comunicación serial UART1. El delay de 45ms permite que
// la carga procese el comando antes de enviar el siguiente.
// ============================================================================
void sendSCPI(String cmd) {
  ITECH.println(cmd);
  delay(45);  // Esperar que la carga ITECH procese el comando
}

// ============================================================================
// FUNCIÓN: takeMeasurements()
// ============================================================================
// PROPÓSITO:
// Lee mediciones instantáneas de la carga ITECH: tensión, corriente y potencia.
// Formato de salida: "V;I;P" con 3 decimales de precisión.
// ============================================================================
void takeMeasurements() {
  DynamicJsonDocument res(512);
  res.clear();                                 // Limpieza de objeto JSON
  String valorMedicion = "0.000;0.000;0.000";  // Limpieza de variable de medición

  // Solicitar las 3 mediciones a la carga
  ITECH.println("MEAS:VOLT?;CURR?;POW?");
  unsigned long t = millis();

  // Esperar respuesta con timeout de 300ms
  while (!ITECH.available() && (millis() - t < 300))
    ;

  if (ITECH.available()) {
    String raw = ITECH.readStringUntil('\n');
    raw.trim();  // Eliminar espacios al inicio/final

    float v = 0.0, c = 0.0, p = 0.0;
    // sscanf intenta extraer los 3 valores flotantes de la cadena
    int parseados = sscanf(raw.c_str(), "%f %f %f", &v, &c, &p);

    if (parseados == 3) {
      // Si se parsearon correctamente: formatear con 3 decimales exactos
      valorMedicion = String(v, 3) + ";" + String(c, 3) + ";" + String(p, 3);
    } else {
      // Si sscanf falla (formato diferente): reemplazar tabuladores
      raw.replace("\t", ";");
      valorMedicion = raw;
    }
  }

  // Enviar resultado JSON al PC
  res["medicion"] = valorMedicion;
  serializeJson(res, Serial);
  Serial.println();
}

// ============================================================================
// FUNCIÓN: configLoad()
// ============================================================================
// PROPÓSITO:
// Configura la carga ITECH en modo LISTA o DINÁMICO según los parámetros
// recibidos en el JSON. Prepara las variables internas y envía comandos SCPI
// iniciales a la carga.
// ============================================================================
void configLoad(String funcion, JsonVariant res, JsonVariant range) {
  // Comandos iniciales comunes a ambos modos
  sendSCPI("SYST:REM");  // Poner en modo remoto (SCPI)
  sendSCPI("INP 0");     // Desactivar entrada (carga OFF)
  sendSCPI("*CLS");      // Limpiar errores previos

  // Obtener rango de corriente desde Config.Range[1]
  // Si no viene dato o es 0, usar valor por defecto 30A
  float currentRange = range[1].as<float>();
  if (currentRange <= 0) currentRange = 30.0;

  if (funcion == "LIST") {
    // ====== CONFIGURACIÓN MODO LIST ======
    runDynamic = false;  // Desactivar modo dinámico si estaba activo

    // Extraer parámetros de Resolution
    totalSteps = res[0] | 0;            // Cantidad de pasos
    float stepCurrent = res[1] | 0.0;   // Corriente por paso
    float stepDuration = res[2] | 0.0;  // Duración de cada paso (segundos)

    // Generar lista escalada: paso 1 = 1×stepCurrent, paso 2 = 2×stepCurrent, etc.
    for (int i = 0; i < totalSteps && i < 30; i++) {
      softwareList[i].current = (i + 1) * stepCurrent;
      softwareList[i].duration = stepDuration;
    }

    // Configurar carga ITECH para modo corriente
    sendSCPI("FUNC CURRent");                           // Función: modo corriente
    sendSCPI("CURRent:RANGe " + String(currentRange));  // Rango máximo
    isListReady = true;                                 // Marcar que la lista está lista para ejecutar
  } else if (funcion == "DYN") {
    // ====== CONFIGURACIÓN MODO DINÁMICO ======
    isListReady = false;  // Desactivar modo lista si estaba activo

    // Extraer parámetros de Resolution: [corrA, tiempoA_seg, corrB, tiempoB_seg]
    dynA = res[0];                                     // Corriente estado A
    dynTimeA = (unsigned long)((float)res[1] * 1000);  // Tiempo A en ms
    dynB = res[2];                                     // Corriente estado B
    dynTimeB = (unsigned long)((float)res[3] * 1000);  // Tiempo B en ms

    // Configurar carga ITECH para modo corriente
    sendSCPI("FUNC CURRent");                           // Función: modo corriente
    sendSCPI("CURRent:RANGe " + String(currentRange));  // Rango máximo
    runDynamic = true;                                  // Activar modo dinámico
    dynState = false;                                   // Comenzar en estado A
    lastDynMillis = millis();                           // Capturar marca de tiempo inicial
  }
}

// ============================================================================
// FUNCIÓN: runSoftwareList()
// ============================================================================
// PROPÓSITO:
// Ejecuta secuencialmente todos los pasos de la lista previamente configurada.
// Aplica cada corriente y espera el tiempo especificado antes de pasar al siguiente.
// ============================================================================
void runSoftwareList() {
  sendSCPI("INP 1");  // Activar carga (comienza a conducir corriente)

  // Ejecutar cada paso de la lista
  for (int i = 0; i < totalSteps; i++) {
    sendSCPI("CURRent " + String(softwareList[i].current, 3));  // Establecer corriente
    delay(softwareList[i].duration * 1000);                     // Esperar (convertir seg a ms)
  }

  isListReady = false;                                // Marcamos que la lista ya fue ejecutada
  sendSCPI("INP 0");                                  // Desactivar carga (carga OFF)
  Serial.println("{\"DEBUG\":\"LIST finalizado\"}");  // Confirmación al PC
}

void serialDebug(String str) {
  str.replace("\"", "\\\"");  // Escapa comillas para JSON válido
  Serial.println("{\"debug\": \"" + str + "\"}");
}

// ============================================================================
// SETUP: Inicialización del sistema
// ============================================================================
// 1. Serial (USB) @9600 bps: Comunicación con PC
// 2. ITECH (UART1) @9600 bps en GPIO 4/5: Comunicación con carga
// 3. Envía JSON de validación Ready/Module para confirmar inicialización
// ============================================================================
void setup() {
  Serial.begin(9600);                       // Inicializar Serial USB para PC
  ITECH.begin(9600, SERIAL_8N1, RX1, TX1);  // Inicializar UART1 para carga
  delay(100);
  sendReady();                              // Confirmación de inicialización estándar
}

// ============================================================================
// LOOP: Bucle principal (se ejecuta continuamente)
// ============================================================================
void loop() {
  // ========== ACTUALIZACIÓN MODO DINÁMICO ==========
  // Si el modo dinámico está activo, alternar entre dos corrientes
  if (runDynamic) {
    unsigned long currentMillis = millis();
    // Determinar cuál es el intervalo actual (A o B)
    unsigned long interval = dynState ? dynTimeB : dynTimeA;

    // Si ha pasado el tiempo del intervalo actual: cambiar estado
    if (currentMillis - lastDynMillis >= interval) {
      lastDynMillis = currentMillis;          // Actualizar marca de tiempo
      dynState = !dynState;                   // Alternar estado (A ↔ B)
      float val = dynState ? dynB : dynA;     // Obtener valor de corriente
      sendSCPI("CURRent " + String(val, 3));  // Enviar a carga
    }
  }

  // ========== PROCESAMIENTO DE COMANDOS JSON ==========
  // Si la PC envía datos por Serial USB
  if (Serial.available()) {
    DynamicJsonDocument doc(1024);  // Buffer 1024 bytes para JSON
    DeserializationError error = deserializeJson(doc, Serial);

    // Si el JSON se parsea correctamente
    if (!error) {
      String funcEn = doc["Function"] | "";  // Clave estándar de useFirmwareValidator
      String funcEs = doc["Funcion"] | "";   // Clave del protocolo de carga
      String start  = doc["Start"] | "";     // Extraer "Start"

      // ===== COMANDO: Validación de firmware =====
      if (funcEn == "info" || funcEs == "info") {
        sendReady();
      }
      // ===== COMANDO: Ping de prueba =====
      else if (funcEs == "ping") {
        serialDebug("ping - pong");
      }
      // ===== COMANDOS: Configurar LIST o DYN =====
      else if (funcEs == "LIST" || funcEs == "DYN") {
        configLoad(funcEs, doc["Config"]["Resolution"], doc["Config"]["Range"]);
        Serial.print("{\"CONF\":\"");
        Serial.print(funcEs);
        Serial.println("\",\"response\":true}");
      }
      // ===== COMANDO: Leer mediciones =====
      else if (start == "Read") {
        takeMeasurements();  // Obtener V, I, P y enviar al PC
      }
      // ===== COMANDO: Activar carga =====
      else if (start == "CFG_ON") {
        if (isListReady) runSoftwareList();  // Si hay lista: ejecutar
        else sendSCPI("INP 1");              // Si no: solo activar
        Serial.println("{\"CONF\":\"CFG_ON\",\"response\":true}");
      }
      // ===== COMANDO: Desactivar carga =====
      else if (start == "CFG_OFF") {
        sendSCPI("INP 0");    // Desactivar carga
        runDynamic = false;   // Detener modo dinámico si estaba activo
        isListReady = false;  // Limpiar bandera de lista
        Serial.println("{\"CONF\":\"CFG_OFF\",\"response\":true}");
      }
    }
  }
}