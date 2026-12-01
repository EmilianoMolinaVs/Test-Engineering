/*
Este firmware ejemplo para el codec funciona en pulsar c5 para toma de datos de microfono y 
salida de audio i2s hacia el amplificador para escuchar por el speaker. 
*/


#include <Arduino.h>
#include <Wire.h>
#include <ESP_I2S.h>
#include <cmath>

// Pines Pulsar C5
constexpr int SDA_PIN = 1;    // QWIIC SDA
constexpr int SCL_PIN = 6;    // QWIIC SCL
constexpr int BCLK_PIN = 27;  // J20 GPIO27: ES8311 SCLK/BCLK
constexpr int WS_PIN = 7;     // J20 GPIO7:  ES8311 LRCK/WS
constexpr int DOUT_PIN = 24;  // D6/GPIO24:  ES8311 ASDOUT -> ESP32 I2S RX
constexpr int DIN_PIN = 26;   // D12/GPIO26: ESP32 I2S TX  -> ES8311 DSDIN
constexpr int MCLK_PIN = 10;  // J20 GPIO10: ES8311 MCLK (256 x fs)

// true = tono senoidal 440 Hz para probar speaker | false = loopback micrófono -> speaker
constexpr bool PLAY_TEST_TONE = true;

constexpr uint8_t ES8311_ADDR = 0x18;
constexpr uint32_t SAMPLE_RATE = 16000;
constexpr size_t SAMPLES_PER_BLOCK = 256;  // 128 pares estéreo (8 ms)
constexpr float TWO_PI_F = 6.2831853f;

I2SClass i2s;
int16_t rxBuffer[SAMPLES_PER_BLOCK];
int16_t txBuffer[SAMPLES_PER_BLOCK];

uint8_t es8311ReadReg(uint8_t reg) {
  Wire.beginTransmission(ES8311_ADDR);
  Wire.write(reg);
  Wire.endTransmission(false);
  Wire.requestFrom(ES8311_ADDR, (uint8_t)1);
  return Wire.available() ? Wire.read() : 0xFF;
}

bool es8311WriteReg(uint8_t reg, uint8_t val) {
  Wire.beginTransmission(ES8311_ADDR);
  Wire.write(reg);
  Wire.write(val);
  return (Wire.endTransmission() == 0);
}

bool es8311InitFullDuplex() {
  // 1. Inmunidad de ruido I2C y pulso completo de reset
  if (!es8311WriteReg(0x44, 0x08)) return false;
  es8311WriteReg(0x44, 0x08);
  if (!es8311WriteReg(0x00, 0x1F)) return false;
  delay(20);
  if (!es8311WriteReg(0x00, 0x00)) return false;

  // 2. Relojes (MCLK = 256 * fs = 4.096 MHz, modo esclavo I2S)
  es8311WriteReg(0x01, 0x30);
  es8311WriteReg(0x02, 0x00);
  es8311WriteReg(0x03, 0x10);
  es8311WriteReg(0x04, 0x10);
  es8311WriteReg(0x05, 0x00);
  es8311WriteReg(0x06, 0x03);
  es8311WriteReg(0x07, 0x00);
  es8311WriteReg(0x08, 0xFF);

  // 3. Formato I2S estándar de 16 bits (entrada DAC y salida ADC)
  es8311WriteReg(0x09, 0x0C);  // SDP IN  (DSDIN -> DAC): 16-bit I2S, unmute
  es8311WriteReg(0x0A, 0x0C);  // SDP OUT (ADC -> ASDOUT): 16-bit I2S, unmute

  // 4. Polarización analógica y VMID
  es8311WriteReg(0x0B, 0x00);
  es8311WriteReg(0x0C, 0x00);
  es8311WriteReg(0x10, 0x1F);
  es8311WriteReg(0x11, 0x7F);

  // 5. Encendido CSM, ADC y DAC
  if (!es8311WriteReg(0x00, 0x80)) return false;  // CSM_ON = 1
  es8311WriteReg(0x01, 0x3F);                     // Relojes MCLK, BCLK, ADC y DAC ON
  es8311WriteReg(0x0D, 0x01);                     // Sección analógica / VMID ON
  delay(50);
  es8311WriteReg(0x0E, 0x02);  // PGA analógico y ADC ON
  es8311WriteReg(0x0F, 0x00);
  es8311WriteReg(0x12, 0x00);  // Encender DAC interno
  es8311WriteReg(0x13, 0x10);  // Habilitar driver de salida OUTP/OUTN

  // 6. Configuración ADC (micrófono)
  es8311WriteReg(0x14, 0x1A);  // Mic analógico MIC1, PGA = 30 dB
  es8311WriteReg(0x15, 0x40);
  es8311WriteReg(0x16, 0x24);
  es8311WriteReg(0x17, 0xBF);  // Volumen digital ADC = 0 dB
  es8311WriteReg(0x1B, 0x0A);
  es8311WriteReg(0x1C, 0x6A);

  // 7. Configuración DAC (speaker) - CLAVE PARA ESCUCHAR AUDIO
  es8311WriteReg(0x31, 0x60);  // Quitar mute digital del DAC
  es8311WriteReg(0x32, 0xB0);  // Volumen DAC (~ -11.5 dB; rango seguro: 0x90..0xBF)
  es8311WriteReg(0x37, 0x48);  // Rampa suave de volumen DAC

  return true;
}

void dumpRegs() {
  const uint8_t regs[] = { 0x00, 0x01, 0x09, 0x0A, 0x12, 0x13, 0x31, 0x32 };
  Serial.print("Readback -> ");
  for (uint8_t r : regs) {
    Serial.printf("0x%02X:%02X ", r, es8311ReadReg(r));
  }
  Serial.println();
}

void fillTestTone(int16_t* buf, size_t samples) {
  static float phase = 0.0f;
  constexpr float freq = 440.0f;
  constexpr float phaseStep = TWO_PI_F * freq / SAMPLE_RATE;

  for (size_t i = 0; i + 1 < samples; i += 2) {
    int16_t s = static_cast<int16_t>(sinf(phase) * 12000.0f);
    buf[i] = s;      // Canal L
    buf[i + 1] = s;  // Canal R
    phase += phaseStep;
    if (phase >= TWO_PI_F) phase -= TWO_PI_F;
  }
}

void setup() {
  Serial.begin(115200);
  delay(1000);

  Wire.begin(SDA_PIN, SCL_PIN);
  Wire.setClock(100000);

  // Full-duplex: TX (DIN_PIN -> DSDIN) y RX (ASDOUT -> DOUT_PIN)
  i2s.setPins(BCLK_PIN, WS_PIN, DIN_PIN, DOUT_PIN, MCLK_PIN);
  if (!i2s.begin(I2S_MODE_STD, SAMPLE_RATE, I2S_DATA_BIT_WIDTH_16BIT,
                 I2S_SLOT_MODE_STEREO, I2S_STD_SLOT_BOTH)) {
    Serial.println("Error: no se pudo iniciar el periférico I2S.");
    while (true) delay(1000);
  }

  if (!es8311InitFullDuplex()) {
    Serial.println("Error: falló la inicialización del ES8311 por I2C.");
    while (true) delay(1000);
  }

  Serial.printf("ES8311 Chip ID: 0x%02X 0x%02X\n",
                es8311ReadReg(0xFD), es8311ReadReg(0xFE));
  dumpRegs();
  Serial.printf("I2S full-duplex listo | RX(ASDOUT)=GPIO%d, TX(DSDIN)=GPIO%d | Modo: %s\n",
                DOUT_PIN, DIN_PIN, PLAY_TEST_TONE ? "Tono 440 Hz" : "Loopback Mic->Speaker");

  // Descartar los primeros ~300 ms (38 bloques de 8 ms) mientras estabiliza VMID/HPF
  for (int i = 0; i < 38; i++) {
    i2s.readBytes(reinterpret_cast<char*>(rxBuffer), sizeof(rxBuffer));
  }
  es8311WriteReg(0x31, 0x00);  // Quitar mute digital del DAC
}

void loop() {
  static uint32_t stereoFrames = 0;
  static int32_t peakL = 0, peakR = 0;
  static uint32_t lastMs = millis();

  size_t bytesRead = i2s.readBytes(reinterpret_cast<char*>(rxBuffer), sizeof(rxBuffer));
  size_t samples = bytesRead / sizeof(int16_t);
  stereoFrames += samples / 2;

  for (size_t i = 0; i + 1 < samples; i += 2) {
    int32_t l = abs(rxBuffer[i]);
    int32_t r = abs(rxBuffer[i + 1]);
    if (l > peakL) peakL = l;
    if (r > peakR) peakR = r;
  }

  // Enviar audio hacia DSDIN del ES8311
  if (bytesRead > 0) {
    if (PLAY_TEST_TONE) {
      fillTestTone(txBuffer, samples);
      i2s.write(reinterpret_cast<const uint8_t*>(txBuffer), bytesRead);
    } else {
      i2s.write(reinterpret_cast<const uint8_t*>(rxBuffer), bytesRead);
    }
  }

  uint32_t now = millis();
  if (now - lastMs >= 500) {
    Serial.printf("frames/s: %lu | peakL: %ld, peakR: %ld\n",
                  (unsigned long)(stereoFrames * 2), (long)peakL, (long)peakR);
    stereoFrames = 0;
    peakL = 0;
    peakR = 0;
    lastMs = now;
  }
}