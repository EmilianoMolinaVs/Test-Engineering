// ==== MAIN CODE JSON AR3775 Expansor ESP32 ====

// --- BIBLIOTECAS ---
#include <Wire.h>
#include <Adafruit_INA219.h>
#include <HardwareSerial.h>
#include <ArduinoJson.h>
#include "Adafruit_HUSB238.h"

// Pines para UART2 (puedes reasignarlos)
#define RX2 D4  // GPIO15 como RX
#define TX2 D5  // GPIO19 como TX

#define RUN_BUTTON 4  // Botón de Arranque

// Pines para comunicación I2C con el sensor de corriente
#define I2C_SDA 6
#define I2C_SCL 7

// Relevador de puerto COM
#define RELAYCom 20

// Relevadores de Accionamiento de Fuente
#define RELAYA 8  //Problema no agarra
#define RELAYB 9

// Relevadores de Inv Polaridad
#define RELAY1 21
#define RELAY2 1

// Relevadores de Cortocircuito
#define RELAY3 14
#define RELAY4 0

// Relevador de switcheo conectores
#define RELAY11 D0
#define RELAY22 D1

// Comunicación UART Creación Objeto
HardwareSerial PagWeb(1);  // Crear objeto para UART2 en PULSAR como PagWeb

Adafruit_HUSB238 husb238;
String cmd = "";

// Comunicación I2C
TwoWire I2CBus = TwoWire(0);
Adafruit_INA219 ina219_in(0x40);
Adafruit_INA219 ina219_out(0x41);  //41

const float shuntOffset_mV = 0.0;  // Offset en vacío para lectura inicial
const float R_SHUNT = 0.05;        // Resistencia Shunt = 50 mΩ
float corrienteSensor = 0;         // Variable de lectura de corriente con el sensor

// JSON para recibir datos
String JSON;                        // Variable que recibe al JSON en crudo de PagWeb
StaticJsonDocument<200> datosJSON;  // Usa StaticJsonDocument para fijar tamaño

// JSON para enviar datos
String JSONCorriente;
StaticJsonDocument<200> enviarJSON;

void setup() {

  // Iniciar UART0 (USB) para depuración
  Serial.begin(115200);
  Serial.println("UART0 listo (USB)");

  // Iniciar UART2 en los pines seleccionados
  PagWeb.begin(115200, SERIAL_8N1, RX2, TX2);
  Serial.println("UART2 iniciado en RX=9, TX=8");

  Wire.begin(I2C_SDA, I2C_SCL);

  // Initialize the HUSB238
  if (husb238.begin(HUSB238_I2CADDR_DEFAULT, &Wire)) {
    Serial.println("HUSB238 initialized successfully.");
  } else {
    Serial.println("Couldn't find HUSB238, check your wiring?");
    //while (1)
  }

  // Configurar pines de relés como salida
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

  // Apagar todos los relés al inicio (HIGH = apagado)
  digitalWrite(RELAYCom, LOW);
  digitalWrite(RELAYA, LOW);
  digitalWrite(RELAYB, LOW);
  digitalWrite(RELAY1, HIGH);
  digitalWrite(RELAY2, HIGH);
  digitalWrite(RELAY3, HIGH);
  digitalWrite(RELAY4, HIGH);

  digitalWrite(RELAY11, HIGH);
  digitalWrite(RELAY22, HIGH);

  sendJSON["System"] = "Ready";
  sendJSON["Module"] = "ESP32 30-pin Expansion Board";

  serializeJson(sendJSON, Serial);
  Serial.println();
  serializeJson(sendJSON, PagWeb);
  PagWeb.println();
}


void loop() {

  if (digitalRead(RUN_BUTTON) == HIGH) {
    delay(200);
    enviarJSON.clear();  // Limpia cualquier dato previo

    if (digitalRead(RUN_BUTTON) == LOW) {
      Serial.println("Arranque por botonera");
      enviarJSON["Run"] = "OK";           // Envio de corriente JSON para corto
      serializeJson(enviarJSON, Serial);  // Envío de datos por JSON a la PagWeb
      Serial.println();
    }
  }


  //  Accionamiento desde PagWeb
  if (Serial.available()) {

    JSON = Serial.readStringUntil('\n');  // Leer hasta newline (JSON en crudo)

    // Deserializa el JSON y guarda la información en datosJSON
    DeserializationError error = deserializeJson(datosJSON, JSON);

    if (!error) {  // Si no hay error de comunicación, EJECUTA

      String Function = datosJSON["Function"];  // Function es la variable de interés del JSON

      int opc = 0;  // Variable de switcheo

      // Llaves JSON de Ejecución de pruebas
      if (Function == "Lectura") opc = 1;
      else if (Function == "Fuente ON") opc = 2;
      else if (Function == "Fuente OFF") opc = 3;

      else if (Function == "5V") opc = 4;
      else if (Function == "12V") opc = 5;
      else if (Function == "AAon") opc = 6;
      else if (Function == "AAoff") opc = 7;
      else if (Function == "BBon") opc = 8;
      else if (Function == "BBoff") opc = 9;

      else if (Function == "info") opc = 15;

      /*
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

      switch (opc) {

        // Lectura de corriente
        case 1:
          digitalWrite(RELAYA, LOW);
          digitalWrite(RELAYB, LOW);
          delay(50);
          Serial.println("Lectura de corriente a la salida");
          enviarJSON.clear();  // Limpia cualquier dato previo

          float valueMax;

          for (int i = 0; i < 10; i++) {
            float valorActual = medirCorriente();
            Serial.println("Medición: " + String(valorActual) + " A");

            if (valorActual > valueMax) {
              valueMax = valorActual;
            }
            delay(50);
          }

          Serial.print("Corriente nominal: ");
          Serial.print(valueMax, 3);
          Serial.println(" A");

          if (fabs(valueMax) > 0.6 && fabs(valueMax) < 1.1) {
            enviarJSON["status"] = "OK";
          } else {
            enviarJSON["status"] = "Fail";
          }

          JSONCorriente = String(valueMax, 2) + " A";  // Empaquetamiento
          enviarJSON["meas"] = JSONCorriente;          // Envio de corriente JSON para corto
          serializeJson(enviarJSON, PagWeb);           // Envío de datos por JSON a la PagWeb
          PagWeb.println();                            // Salto de línea para delimitar
          break;

        case 2:
          digitalWrite(RELAYA, LOW);  // Activo
          digitalWrite(RELAYB, LOW);  // Activo
          break;

        case 3:
          digitalWrite(RELAYA, LOW);
          digitalWrite(RELAYB, LOW);
          break;

        case 4:
          {
            HUSB238_PDSelection sel;
            sel = PD_SRC_5V;
            if (husb238.isVoltageDetected(sel)) {
              husb238.selectPD(sel);
              husb238.requestPD();
              Serial.println("OK:SET 5V");
            } else {
              Serial.println("ERR:UNAVAILABLE");
            }
            break;
          }

        case 5:
          {
            HUSB238_PDSelection sel;
            sel = PD_SRC_15V;
            if (husb238.isVoltageDetected(sel)) {
              husb238.selectPD(sel);
              husb238.requestPD();
              Serial.println("OK:SET 15V");
            } else {
              Serial.println("ERR:UNAVAILABLE");
            }
            break;
          }

        case 6:
          digitalWrite(RELAY11, LOW);
          digitalWrite(RELAY11, LOW);
          break;

        case 7:
          digitalWrite(RELAY11, HIGH);
          digitalWrite(RELAY11, HIGH);
          break;

        case 8:
          digitalWrite(RELAY22, LOW);
          digitalWrite(RELAY22, LOW);
          break;

        case 9:
          digitalWrite(RELAY22, HIGH);
          digitalWrite(RELAY22, HIGH);
          break;

        case 15:
          sendJSON.clear();
          break;
      }
    }

    else {
      Serial.print("Error de JSON: ");
      Serial.println(error.c_str());
    }
  }


  // Falso contacto
  else {
    digitalWrite(RELAY1, HIGH);
    digitalWrite(RELAY2, HIGH);
    digitalWrite(RELAY3, HIGH);
    digitalWrite(RELAY4, HIGH);
  }
}  // void loop()


// ## DECLARACIÓN DE FUNCIONES ##

// ==== Medición INA219 ====
float medirCorriente() {

  float shunt_mV = ina219_out.getShuntVoltage_mV();
  float bus_V = ina219_out.getBusVoltage_V();

  shunt_mV -= shuntOffset_mV;
  float shunt_V = shunt_mV / 1000.0;
  float current_A = shunt_V / R_SHUNT;  // Corriente de interés
  float load_V = bus_V + shunt_V;
  float power_W = load_V * current_A;

  return current_A;
}
