#include <Arduino.h>
#include <Wire.h>
#include <ESP_I2S.h>
#include <cmath>
#include <cstring>

// Pines Pulsar C5
constexpr int SDA_PIN = 1;    // QWIIC SDA
constexpr int SCL_PIN = 6;    // QWIIC SCL
constexpr int BCLK_PIN = 27;  // J20 GPIO27: ES8311 SCLK/BCLK
constexpr int WS_PIN = 7;     // J20 GPIO7:  ES8311 LRCK/WS
constexpr int DOUT_PIN = 24;  // D6/GPIO24:  ES8311 ASDOUT -> ESP32 I2S RX
constexpr int DIN_PIN = 26;   // D12/GPIO26: ESP32 I2S TX  -> ES8311 DSDIN
constexpr int MCLK_PIN = 10;  // J20 GPIO10: ES8311 MCLK (256 x fs)

constexpr uint8_t ES8311_ADDR = 0x18;
constexpr uint32_t SAMPLE_RATE = 22050;
constexpr size_t BLOCK_FRAMES = 512;                 // ~23.2 ms por bloque (sin underruns)
constexpr size_t BLOCK_SAMPLES = BLOCK_FRAMES * 2;   // Estéreo (L + R)
constexpr size_t REC_SAMPLES = SAMPLE_RATE * 5 / 2;  // 2.5 s mono (~110 KB RAM)
constexpr float TWO_PI_F = 6.2831853f;

I2SClass i2s;
int16_t ioBuffer[BLOCK_SAMPLES];
int16_t recBuffer[REC_SAMPLES];

uint8_t dacVolume = 0xC8;  // +4.5 dB (0xBF = 0 dB, 0xD0 = +8.5 dB, 0xE0 = +16.5 dB)

bool es8311WriteReg(uint8_t reg, uint8_t val) {
  Wire.beginTransmission(ES8311_ADDR);
  Wire.write(reg);
  Wire.write(val);
  return (Wire.endTransmission() == 0);
}

uint8_t es8311ReadReg(uint8_t reg) {
  Wire.beginTransmission(ES8311_ADDR);
  Wire.write(reg);
  Wire.endTransmission(false);
  Wire.requestFrom(ES8311_ADDR, (uint8_t)1);
  return Wire.available() ? Wire.read() : 0xFF;
}

void setDacMute(bool mute) {
  es8311WriteReg(0x31, mute ? 0x60 : 0x00);
}

bool es8311Init() {
  // 1. Inmunidad I2C y reset completo
  if (!es8311WriteReg(0x44, 0x08)) return false;
  es8311WriteReg(0x44, 0x08);
  if (!es8311WriteReg(0x00, 0x1F)) return false;
  delay(20);
  if (!es8311WriteReg(0x00, 0x00)) return false;

  // 2. Relojes (MCLK = 256 * fs, modo esclavo I2S)
  es8311WriteReg(0x01, 0x30);
  es8311WriteReg(0x02, 0x00);
  es8311WriteReg(0x03, 0x10);
  es8311WriteReg(0x04, 0x10);
  es8311WriteReg(0x05, 0x00);
  es8311WriteReg(0x06, 0x03);
  es8311WriteReg(0x07, 0x00);
  es8311WriteReg(0x08, 0xFF);

  // 3. I2S estándar 16-bit
  es8311WriteReg(0x09, 0x0C);
  es8311WriteReg(0x0A, 0x0C);

  // 4. Polarización analógica y VMID
  es8311WriteReg(0x0B, 0x00);
  es8311WriteReg(0x0C, 0x00);
  es8311WriteReg(0x10, 0x1F);
  es8311WriteReg(0x11, 0x7F);

  // 5. Encendido CSM, ADC y DAC
  if (!es8311WriteReg(0x00, 0x80)) return false;
  es8311WriteReg(0x01, 0x3F);
  es8311WriteReg(0x0D, 0x01);
  delay(50);
  es8311WriteReg(0x0E, 0x02);
  es8311WriteReg(0x0F, 0x00);
  es8311WriteReg(0x12, 0x00);
  es8311WriteReg(0x13, 0x10);

  // 6. ADC (micrófono) con relación señal/ruido limpia
  es8311WriteReg(0x14, 0x18);  // Mic analógico MIC1, PGA = 24 dB (menos ruido que 30 dB)
  es8311WriteReg(0x15, 0x40);
  es8311WriteReg(0x16, 0x04);  // ADC_SCALE = 24 dB (valor limpio del datasheet)
  es8311WriteReg(0x17, 0xC7);  // Volumen digital ADC = +4 dB
  es8311WriteReg(0x1B, 0x0A);  // Filtro pasa-altas etapa 1
  es8311WriteReg(0x1C, 0x6A);  // Filtro pasa-altas etapa 2 / cancelación DC

  // 7. DAC (speaker) listo, arrancando en mute hasta que se reproduzca algo
  es8311WriteReg(0x37, 0x08);  // Bypass EQ, respuesta rápida sin fade lento
  es8311WriteReg(0x32, dacVolume);
  setDacMute(true);

  return true;
}

void flushTxSilence(int blocks = 4) {
  memset(ioBuffer, 0, sizeof(ioBuffer));
  for (int i = 0; i < blocks; i++) {
    i2s.write(reinterpret_cast<const uint8_t*>(ioBuffer), sizeof(ioBuffer));
  }
}

// Reproduce la melodía "Greeting" (C5, E5, G5, C6 + bajo C3) con armónicos estilo piano
void playGreeting() {
  struct Note {
    float freq;
    float durationS;
  };
  const Note notes[] = {
    { 523.25f, 0.165f },  // C5
    { 659.25f, 0.165f },  // E5
    { 783.99f, 0.165f },  // G5
    { 1046.50f, 0.85f }   // C6
  };
  constexpr float bassFreq = 130.81f;  // C3

  Serial.printf("Reproduciendo melodia Greeting (DAC 0x32 = 0x%02X)...\n", dacVolume);
  flushTxSilence(2);
  setDacMute(false);

  float bassPhase = 0.0f;
  float bassStep = TWO_PI_F * bassFreq / SAMPLE_RATE;

  for (const auto& n : notes) {
    size_t totalFrames = static_cast<size_t>(n.durationS * SAMPLE_RATE);
    float melPhase = 0.0f;
    float melStep = TWO_PI_F * n.freq / SAMPLE_RATE;
    size_t done = 0;

    while (done < totalFrames) {
      size_t chunk = min(BLOCK_FRAMES, totalFrames - done);
      for (size_t i = 0; i < chunk; i++) {
        float t = static_cast<float>(done + i) / SAMPLE_RATE;
        float attack = (t < 0.005f) ? (t / 0.005f) : 1.0f;
        float env = attack * expf(-t / 0.45f);
        float benv = expf(-t / 0.06f);

        float mel = (sinf(melPhase)
                     + benv * (0.35f * sinf(2.0f * melPhase) + 0.20f * sinf(3.0f * melPhase) + 0.10f * sinf(4.0f * melPhase)))
                    * env * 11000.0f;
        float bass = (sinf(bassPhase) + 0.15f * sinf(2.0f * bassPhase)) * 5000.0f;

        int32_t mix = static_cast<int32_t>(mel + bass);
        if (mix > 32767) mix = 32767;
        if (mix < -32768) mix = -32768;

        ioBuffer[2 * i] = static_cast<int16_t>(mix);
        ioBuffer[2 * i + 1] = static_cast<int16_t>(mix);

        melPhase += melStep;
        if (melPhase >= TWO_PI_F) melPhase -= TWO_PI_F;
        bassPhase += bassStep;
        if (bassPhase >= TWO_PI_F) bassPhase -= TWO_PI_F;
      }
      i2s.write(reinterpret_cast<const uint8_t*>(ioBuffer), chunk * 2 * sizeof(int16_t));
      done += chunk;
    }
  }

  flushTxSilence(4);
  setDacMute(true);
  Serial.println("Listo.");
}

// Graba 2.5 s del micrófono sin acople y luego los reproduce limpio por el speaker
void recordAndPlayback() {
  setDacMute(true);
  Serial.println("\n[GRABANDO 2.5 s] Habla cerca del microfono...");

  // Descartar bloques iniciales para vaciar el DMA RX
  for (int i = 0; i < 6; i++) {
    i2s.readBytes(reinterpret_cast<char*>(ioBuffer), sizeof(ioBuffer));
  }

  size_t recorded = 0;
  int32_t peak = 0;
  while (recorded < REC_SAMPLES) {
    size_t framesToGet = min(BLOCK_FRAMES, REC_SAMPLES - recorded);
    size_t bytesRead = i2s.readBytes(reinterpret_cast<char*>(ioBuffer),
                                     framesToGet * 2 * sizeof(int16_t));
    size_t frames = bytesRead / (2 * sizeof(int16_t));
    for (size_t i = 0; i < frames; i++) {
      int16_t s = ioBuffer[2 * i];  // Canal mono del ES8311
      recBuffer[recorded++] = s;
      int32_t lvl = abs(s);
      if (lvl > peak) peak = lvl;
    }
  }

  Serial.printf("[REPRODUCIENDO] Pico capturado: %ld / 32767 (DAC 0x32 = 0x%02X)\n",
                (long)peak, dacVolume);

  // Normalización suave si la voz quedó baja (hasta x4, evitando recorte)
  float gain = 1.0f;
  if (peak > 150 && peak < 20000) {
    gain = min(4.0f, 22000.0f / static_cast<float>(peak));
  }

  flushTxSilence(2);
  setDacMute(false);

  size_t played = 0;
  while (played < REC_SAMPLES) {
    size_t chunk = min(BLOCK_FRAMES, REC_SAMPLES - played);
    for (size_t i = 0; i < chunk; i++) {
      int32_t s = static_cast<int32_t>(recBuffer[played + i] * gain);
      if (s > 32767) s = 32767;
      if (s < -32768) s = -32768;
      ioBuffer[2 * i] = static_cast<int16_t>(s);
      ioBuffer[2 * i + 1] = static_cast<int16_t>(s);
    }
    i2s.write(reinterpret_cast<const uint8_t*>(ioBuffer), chunk * 2 * sizeof(int16_t));
    played += chunk;
  }

  flushTxSilence(4);
  setDacMute(true);
  Serial.println("Reproduccion terminada.");
}

void printMenu() {
  Serial.println("\nComandos en Monitor Serie:");
  Serial.println("  1 -> Reproducir melodia Greeting (prueba de speaker)");
  Serial.println("  2 -> Grabar 2.5 s de microfono y reproducir");
  Serial.println("  + / - -> Subir o bajar volumen del DAC (reg 0x32)");
}

void setup() {
  Serial.begin(115200);
  delay(1000);

  Wire.begin(SDA_PIN, SCL_PIN);
  Wire.setClock(100000);

  i2s.setPins(BCLK_PIN, WS_PIN, DIN_PIN, DOUT_PIN, MCLK_PIN);
  if (!i2s.begin(I2S_MODE_STD, SAMPLE_RATE, I2S_DATA_BIT_WIDTH_16BIT,
                 I2S_SLOT_MODE_STEREO, I2S_STD_SLOT_BOTH)) {
    Serial.println("Error: fallo inicio I2S.");
    while (true) delay(1000);
  }

  if (!es8311Init()) {
    Serial.println("Error: fallo inicio ES8311.");
    while (true) delay(1000);
  }

  Serial.printf("ES8311 ID: 0x%02X 0x%02X | %lu Hz\n",
                es8311ReadReg(0xFD), es8311ReadReg(0xFE), (unsigned long)SAMPLE_RATE);
  printMenu();
  playGreeting();
}

void loop() {
  if (Serial.available()) {
    char cmd = Serial.read();
    if (cmd == '1') {
      playGreeting();
    } else if (cmd == '2') {
      recordAndPlayback();
    } else if (cmd == '+') {
      dacVolume = (dacVolume <= 0xE0) ? (dacVolume + 0x08) : 0xE8;
      es8311WriteReg(0x32, dacVolume);
      Serial.printf("Volumen DAC 0x32 = 0x%02X\n", dacVolume);
    } else if (cmd == '-') {
      dacVolume = (dacVolume >= 0x88) ? (dacVolume - 0x08) : 0x80;
      es8311WriteReg(0x32, dacVolume);
      Serial.printf("Volumen DAC 0x32 = 0x%02X\n", dacVolume);
    }
  }
}