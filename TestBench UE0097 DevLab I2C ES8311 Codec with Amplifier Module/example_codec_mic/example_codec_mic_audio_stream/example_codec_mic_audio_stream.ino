#include <Arduino.h>
#include <Wire.h>
#include <driver/i2s_std.h>
#include <cmath>

// Pines Pulsar C5
constexpr int SDA_PIN  = 1;   // QWIIC SDA
constexpr int SCL_PIN  = 6;   // QWIIC SCL
constexpr int BCLK_PIN = 27;  // J20 GPIO27: ES8311 SCLK/BCLK
constexpr int WS_PIN   = 7;   // J20 GPIO7:  ES8311 LRCK/WS
constexpr int DOUT_PIN = 24;  // D6/GPIO24:  ES8311 ASDOUT -> ESP32 I2S RX
constexpr int MCLK_PIN = 10;  // J20 GPIO10: ES8311 MCLK (256 x fs = 12.288 MHz)

constexpr uint8_t  ES8311_ADDR   = 0x18;
constexpr uint32_t SAMPLE_RATE   = 48000;  // Debe coincidir con el reproductor web y pc_audio_pulsar.py
constexpr float    INPUT_GAIN    = 0.3f;   // 0.0 .. 1.0 -> 0 .. 42 dB en pasos de 6 dB (0.6 = 24 dB)
constexpr size_t   FRAME_SAMPLES = 512;

// Trama binaria idéntica al script de MicroPython:
// b"AU" + uint16_le(512) + 512 * int16_le + uint16_le(sum(samples) & 0xFFFF)
struct __attribute__((packed)) AudioFramePacket {
  uint8_t  magic[2];
  uint16_t sampleCount;
  int16_t  samples[FRAME_SAMPLES];
  uint16_t checksum;
};

static i2s_chan_handle_t rxChan = nullptr;
static AudioFramePacket  packet = {};
static int16_t           discardBuf[FRAME_SAMPLES];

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

void printI2CScan() {
  Serial.println("I2C scan:");
  int found = 0;
  for (uint8_t addr = 1; addr < 127; addr++) {
    Wire.beginTransmission(addr);
    if (Wire.endTransmission() == 0) {
      Serial.printf("  - 0x%02X\n", addr);
      found++;
    }
  }
  if (found == 0) {
    Serial.println("  - no devices found");
  }
}

// Convierte INPUT_GAIN (0.0..1.0) al registro 0x16 del ES8311 (0..42 dB en pasos de 6 dB)
uint8_t gainToAdcScaleReg(float gain) {
  if (gain < 0.0f) gain = 0.0f;
  if (gain > 1.0f) gain = 1.0f;
  uint8_t step = static_cast<uint8_t>(lroundf(gain * 7.0f));  // 0..7 -> 0..42 dB
  return static_cast<uint8_t>(0x20 | (step & 0x07));
}

bool initI2SRx() {
  // 16 descriptores * 1024 muestras mono * 2 bytes = 32,768 bytes (ibuf = 32768)
  i2s_chan_config_t chanCfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
  chanCfg.dma_desc_num  = 16;
  chanCfg.dma_frame_num = 1024;
  chanCfg.auto_clear    = true;

  if (i2s_new_channel(&chanCfg, nullptr, &rxChan) != ESP_OK) {
    return false;
  }

  i2s_std_config_t stdCfg = {};
  stdCfg.clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(SAMPLE_RATE);
  stdCfg.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;

  stdCfg.slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(
      I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO);
  stdCfg.slot_cfg.slot_mask = I2S_STD_SLOT_LEFT;

  stdCfg.gpio_cfg.mclk = static_cast<gpio_num_t>(MCLK_PIN);
  stdCfg.gpio_cfg.bclk = static_cast<gpio_num_t>(BCLK_PIN);
  stdCfg.gpio_cfg.ws   = static_cast<gpio_num_t>(WS_PIN);
  stdCfg.gpio_cfg.dout = I2S_GPIO_UNUSED;
  stdCfg.gpio_cfg.din  = static_cast<gpio_num_t>(DOUT_PIN);

  if (i2s_channel_init_std_mode(rxChan, &stdCfg) != ESP_OK) {
    return false;
  }
  return (i2s_channel_enable(rxChan) == ESP_OK);
}

bool es8311InitRx48k(float gain) {
  // 1. Inmunidad de ruido I2C y pulso completo de reset
  if (!es8311WriteReg(0x44, 0x08)) return false;
  es8311WriteReg(0x44, 0x08);
  if (!es8311WriteReg(0x00, 0x1F)) return false;
  delay(20);
  if (!es8311WriteReg(0x00, 0x00)) return false;

  // Validar Chip ID (0x83 0x11)
  if (es8311ReadReg(0xFD) != 0x83 || es8311ReadReg(0xFE) != 0x11) {
    return false;
  }

  // 2. Relojes para MCLK = 12.288 MHz y fs = 48 kHz (ratio 256x, modo esclavo)
  es8311WriteReg(0x01, 0x30);
  es8311WriteReg(0x02, 0x00);  // pre_div = 1, pre_multi = x1
  es8311WriteReg(0x03, 0x10);  // single speed, ADC OSR = 0x10
  es8311WriteReg(0x04, 0x10);  // DAC OSR = 0x10
  es8311WriteReg(0x05, 0x00);  // adc_div = 1, dac_div = 1
  es8311WriteReg(0x06, 0x03);  // bclk_div = 4
  es8311WriteReg(0x07, 0x00);  // LRCK H
  es8311WriteReg(0x08, 0xFF);  // LRCK L (256)

  // 3. Formato I2S estándar de 16 bits
  es8311WriteReg(0x09, 0x0C);  // SDP IN:  16-bit I2S
  es8311WriteReg(0x0A, 0x0C);  // SDP OUT: 16-bit I2S, unmute

  // 4. Polarización analógica y referencia VMID
  es8311WriteReg(0x0B, 0x00);
  es8311WriteReg(0x0C, 0x00);
  es8311WriteReg(0x10, 0x1F);
  es8311WriteReg(0x11, 0x7F);

  // 5. Encender CSM y únicamente la ruta de captura (ADC)
  if (!es8311WriteReg(0x00, 0x80)) return false;  // CSM_ON = 1
  es8311WriteReg(0x01, 0x3F);                     // Habilitar relojes MCLK/BCLK/ADC
  es8311WriteReg(0x0D, 0x01);                     // Sección analógica y VMID ON
  delay(50);
  es8311WriteReg(0x0E, 0x02);  // PGA analógico y modulador ADC ON
  es8311WriteReg(0x0F, 0x00);  // Modo normal
  es8311WriteReg(0x12, 0x02);  // Mantener DAC apagado durante prueba de micrófono
  es8311WriteReg(0x13, 0x00);  // Mantener driver OUTP/OUTN apagado

  // 6. Entrada de micrófono analógico (MIC1P-MIC1N) y cadena ADC
  es8311WriteReg(0x14, 0x1A);                    // MIC1 diferencial, PGA = 30 dB
  es8311WriteReg(0x15, 0x40);                    // Rampa de volumen ADC
  es8311WriteReg(0x16, gainToAdcScaleReg(gain)); // Escala ADC: 0x24 = 24 dB (INPUT_GAIN = 0.6)
  es8311WriteReg(0x17, 0xBF);                    // Volumen digital ADC = 0 dB
  es8311WriteReg(0x1B, 0x0A);                    // Filtro pasa-altas etapa 1
  es8311WriteReg(0x1C, 0x6A);                    // Filtro pasa-altas etapa 2 / cancelación DC

  return true;
}

bool readExactMonoFrame(int16_t* dst, size_t sampleCount) {
  uint8_t* raw = reinterpret_cast<uint8_t*>(dst);
  size_t totalBytes = sampleCount * sizeof(int16_t);
  size_t filled = 0;

  while (filled < totalBytes) {
    size_t bytesRead = 0;
    esp_err_t err = i2s_channel_read(rxChan, raw + filled, totalBytes - filled,
                                     &bytesRead, pdMS_TO_TICKS(100));
    if (err != ESP_OK && err != ESP_ERR_TIMEOUT) {
      return false;
    }
    filled += bytesRead;
  }
  return true;
}

void writeAllSerial(const uint8_t* data, size_t len) {
  size_t sent = 0;
  uint32_t startMs = millis();

  while (sent < len) {
    size_t n = Serial.write(data + sent, len - sent);
    if (n > 0) {
      sent += n;
      startMs = millis();
    } else {
      // Evita bloqueo indefinido si el host cierra el puerto abruptamente
      if (millis() - startMs > 100) {
        break;
      }
      delayMicroseconds(200);
    }
  }
}

void setup() {
  Serial.begin(921600);  // En USB CDC nativo corre a velocidad USB Full-Speed (~12 Mbps)

  Wire.begin(SDA_PIN, SCL_PIN);
  Wire.setClock(100000);

  // 1. Iniciar I2S primero para entregar MCLK = 12.288 MHz al ES8311
  if (!initI2SRx()) {
    delay(1000);
    Serial.println("ES8311 microphone startup failed: I2S init error");
    while (true) delay(1000);
  }

  // 2. Configurar ES8311 en modo captura 48 kHz
  if (!es8311InitRx48k(INPUT_GAIN)) {
    delay(1000);
    Serial.println("ES8311 microphone startup failed: I2C/ChipID error");
    printI2CScan();
    while (true) delay(1000);
  }

  // 3. Descartar ~200 ms iniciales mientras estabilizan VMID y el filtro pasa-altas
  for (int i = 0; i < 20; i++) {
    readExactMonoFrame(discardBuf, FRAME_SAMPLES);
  }

  // Cabecera fija de cada paquete
  packet.magic[0]    = 'A';
  packet.magic[1]    = 'U';
  packet.sampleCount = static_cast<uint16_t>(FRAME_SAMPLES);
}

void loop() {
  // Modo reposo: mantener drenado el buffer DMA hasta recibir 'R'
  if (Serial.available() <= 0) {
    size_t dummy = 0;
    i2s_channel_read(rxChan, discardBuf, sizeof(discardBuf), &dummy, pdMS_TO_TICKS(10));
    return;
  }

  if (Serial.read() != 'R') {
    return;
  }

  Serial.write("RAW\r\n", 5);

  // Modo streaming continuo hasta recibir 'S'
  while (true) {
    bool stopStreaming = false;
    while (Serial.available() > 0) {
      int cmd = Serial.read();
      if (cmd == 'S') {
        stopStreaming = true;
        break;
      } else if (cmd == 'R') {
        Serial.write("RAW\r\n", 5);
      }
    }
    if (stopStreaming) {
      break;
    }

    if (!readExactMonoFrame(packet.samples, FRAME_SAMPLES)) {
      continue;
    }

    uint32_t sum = 0;
    for (size_t i = 0; i < FRAME_SAMPLES; i++) {
      sum += static_cast<uint16_t>(packet.samples[i]);
    }
    packet.checksum = static_cast<uint16_t>(sum & 0xFFFF);

    writeAllSerial(reinterpret_cast<const uint8_t*>(&packet), sizeof(packet));
  }
}