/*
Este firmware realiza un muestreo y lectura de 4 tipos de onda en 4 repeticiones y envia
los datos a un script de python para su analisis
*/


// Paso 1: Reproduccion de 4 ondas + captura de microfono en modo Full-Duplex (RXTX)
// Placa: Pulsar C5 (ESP32-C5) + Codec ES8311
#include <DevLab_Codec_ES.h>
#include <DevLab_I2SCodecStream.h>
#include <math.h>
#include <string.h>
#include <driver/gpio.h>

// --- Pines I2C e I2S ---
#define SDAPIN 1
#define SCLPIN 6
#define MCLKPIN 10
#define BCLKPIN 27
#define WSPIN 7
#define DOPIN 26  // Pulsar C5 TX -> ES8311 SDIN (bocina)
#define DIPIN 24

#define I2CSPEED 200000
#define ES8311_ADDR 0x18

// --- Parametros de captura ---
constexpr uint32_t SAMPLE_RATE = 22050;
constexpr float TEST_FREQ = SAMPLE_RATE / 16.0f;  // 1378.125 Hz (16 muestras/ciclo exactas)
constexpr size_t FRAMES_PER_BLK = 128;            // 512 bytes (~5.8 ms) = 1 bufer DMA exacto
constexpr size_t SETTLE_BLOCKS = 50;              // ~290 ms
constexpr size_t CAPTURE_BLOCKS = 64;             // 64 * 128 = 8192 muestras (~371 ms)
constexpr size_t SILENCE_BLOCKS = 30;             // ~174 ms
constexpr size_t CAPTURE_SAMPLES = FRAMES_PER_BLK * CAPTURE_BLOCKS;

// Selecciona 0 para canal izquierdo (L) o 1 para derecho (R) una vez verificado
#define MIC_CHANNEL 0

// --- Objetos de audio ---
AudioInfo audio_info(SAMPLE_RATE, 2, 16);

SineWaveGenerator<int16_t> sine_wave(6000);
SquareWaveGenerator<int16_t> square_wave(3600);
SawToothGenerator<int16_t> saw_wave(5000);
PinkNoiseGenerator<int16_t> pink_noise(15000);

SoundGenerator<int16_t>* waves[] = { &sine_wave, &square_wave, &saw_wave, &pink_noise };
const char* wave_names[] = { "Sinusoidal", "Cuadrada", "DienteSierra", "RuidoRosa" };
constexpr size_t NUM_WAVES = sizeof(waves) / sizeof(waves[0]);

GeneratedSoundStream<int16_t> sound_stream(sine_wave);
DriverPins my_pins;
AudioBoard audio_board(AudioDriverES8311, my_pins);
I2SCodecStream i2s_stream(audio_board);
TwoWire myWire(0);

// --- Buferes en RAM (evitan asignacion dinamica) ---
int16_t tx_chunk[FRAMES_PER_BLK * 2];
int16_t rx_chunk[FRAMES_PER_BLK * 2];
int16_t rx_capture[CAPTURE_SAMPLES];  // 16 KB en SRAM

bool audio_ready = false;

int readCodecRegister(byte address) {
  myWire.beginTransmission(ES8311_ADDR);
  myWire.write(address);
  if (myWire.endTransmission(false) != 0) return -1;
  if (myWire.requestFrom((uint8_t)ES8311_ADDR, (uint8_t)1) != 1) return -1;
  return myWire.read();
}

void printCodecState() {
  // Incluye registros DAC (09,12,31,32) y ADC/Mic (0A,0E,14,17)
  const byte addresses[] = { 0x09, 0x0A, 0x0D, 0x0E, 0x10, 0x11, 0x12, 0x14, 0x15, 0x16, 0x17,
                             0x18, 0x1C, 0x31, 0x32, 0x37, 0xFD, 0xFE };

  Serial.print("ES8311 regs:");
  for (byte address : addresses) {
    const int value = readCodecRegister(address);
    if (value < 0) Serial.printf(" %02X=ERR", address);
    else Serial.printf(" %02X=%02X", address, value);
  }
  Serial.println();
}

void flushSilence() {
  memset(tx_chunk, 0, sizeof(tx_chunk));
  for (size_t b = 0; b < SILENCE_BLOCKS; ++b) {
    i2s_stream.write((uint8_t*)tx_chunk, sizeof(tx_chunk));
    i2s_stream.readBytes((uint8_t*)rx_chunk, sizeof(rx_chunk));
  }
}

bool readExactRX(uint8_t* dst, size_t len) {
  size_t total = 0;
  while (total < len) {
    size_t n = i2s_stream.readBytes(dst + total, len - total);
    if (n == 0) return false;
    total += n;
  }
  return true;
}

bool writeExactTX(const uint8_t* src, size_t len) {
  size_t total = 0;
  while (total < len) {
    size_t n = i2s_stream.write(src + total, len - total);
    if (n == 0) return false;
    total += n;
  }
  return true;
}

void captureAndInspectWave(SoundGenerator<int16_t>& wave, const char* name) {
  sound_stream.setInput(wave);

  for (size_t b = 0; b < SETTLE_BLOCKS; ++b) {
    sound_stream.readBytes((uint8_t*)tx_chunk, sizeof(tx_chunk));
    writeExactTX((uint8_t*)tx_chunk, sizeof(tx_chunk));
    readExactRX((uint8_t*)rx_chunk, sizeof(rx_chunk));
  }

  size_t idx = 0;
  size_t peak_idx = 0;
  int32_t peak_l = 0;
  int64_t sum_sq_l = 0;
  uint32_t lr_mismatch = 0;
  uint32_t io_err = 0;

  for (size_t b = 0; b < CAPTURE_BLOCKS; ++b) {
    sound_stream.readBytes((uint8_t*)tx_chunk, sizeof(tx_chunk));
    if (!writeExactTX((uint8_t*)tx_chunk, sizeof(tx_chunk))) io_err++;
    if (!readExactRX((uint8_t*)rx_chunk, sizeof(rx_chunk))) io_err++;

    for (size_t i = 0; i < FRAMES_PER_BLK; ++i) {
      const int16_t s_l = rx_chunk[2 * i];
      const int16_t s_r = rx_chunk[2 * i + 1];
      if (s_l != s_r) lr_mismatch++;

      const int32_t abs_l = abs((int32_t)s_l);
      if (abs_l > peak_l) {
        peak_l = abs_l;
        peak_idx = idx;
      }
      sum_sq_l += (int64_t)s_l * s_l;
      rx_capture[idx++] = (MIC_CHANNEL == 0) ? s_l : s_r;
    }
  }

  flushSilence();

  const float rms_l = sqrtf((float)sum_sq_l / (float)CAPTURE_SAMPLES);
  const float crest = (rms_l > 0.0f) ? ((float)peak_l / rms_l) : 0.0f;

  Serial.printf("[%-12s] Peak: %5ld | RMS: %7.1f | Crest: %5.2f | L!=R: %lu | IOerr: %lu",
                name, (long)peak_l, rms_l, crest,
                (unsigned long)lr_mismatch, (unsigned long)io_err);

  // Si hay pico anomalo, imprime las 5 muestras alrededor del pico
  if (crest > 4.5f) {
    int p = (int)peak_idx;
    Serial.print(" | Pico@");
    Serial.print(p);
    Serial.print(": [");
    for (int k = p - 2; k <= p + 2; ++k) {
      if (k >= 0 && k < (int)CAPTURE_SAMPLES) Serial.printf("%d ", rx_capture[k]);
    }
    Serial.print("]");
  }
  Serial.println();
}

void writeSerialExact(const uint8_t* data, size_t len) {
  size_t sent = 0;
  while (sent < len) {
    size_t chunk = (len - sent > 512) ? 512 : (len - sent);
    sent += Serial.write(data + sent, chunk);
  }
  Serial.flush();
}

void runBinarySweep() {
  flushSilence();
  Serial.println("BEGIN_SWEEP");

  for (size_t w = 0; w < NUM_WAVES; ++w) {
    sound_stream.setInput(*waves[w]);

    for (size_t b = 0; b < SETTLE_BLOCKS; ++b) {
      sound_stream.readBytes((uint8_t*)tx_chunk, sizeof(tx_chunk));
      writeExactTX((uint8_t*)tx_chunk, sizeof(tx_chunk));
      readExactRX((uint8_t*)rx_chunk, sizeof(rx_chunk));
    }

    size_t idx = 0;
    uint32_t checksum = 0;
    for (size_t b = 0; b < CAPTURE_BLOCKS; ++b) {
      sound_stream.readBytes((uint8_t*)tx_chunk, sizeof(tx_chunk));
      writeExactTX((uint8_t*)tx_chunk, sizeof(tx_chunk));
      readExactRX((uint8_t*)rx_chunk, sizeof(rx_chunk));

      for (size_t i = 0; i < FRAMES_PER_BLK; ++i) {
        const int16_t s = (MIC_CHANNEL == 0) ? rx_chunk[2 * i] : rx_chunk[2 * i + 1];
        rx_capture[idx++] = s;
        checksum += (uint16_t)s;
      }
    }

    flushSilence();

    // Cabecera ASCII + datos binarios int16 little-endian + checksum
    Serial.printf("WAVE,%s,%u,%lu\n", wave_names[w], (unsigned)CAPTURE_SAMPLES, (unsigned long)SAMPLE_RATE);
    writeSerialExact((const uint8_t*)rx_capture, sizeof(rx_capture));
    Serial.printf("ENDWAVE,%lu\n", (unsigned long)checksum);
  }

  Serial.println("END_SWEEP");
}


void runFullSweep() {
  Serial.println("\n--- Iniciando barrido de 4 ondas (RXTX) ---");
  flushSilence();
  for (size_t i = 0; i < NUM_WAVES; ++i) {
    captureAndInspectWave(*waves[i], wave_names[i]);
  }
  Serial.println("--- Barrido finalizado ---\n");
}

void setup() {
  Serial.begin(921600);
  AudioLogger::instance().begin(Serial, AudioLogger::Warning);
  AudioDriverLogger.begin(Serial, AudioDriverLogLevel::Warning);
  delay(2000);

  Serial.println("Iniciando prueba Full-Duplex ES8311...");

  const unit_devlab::ES8311Pinout codecPins{
    SDAPIN, SCLPIN, MCLKPIN, BCLKPIN, WSPIN, DOPIN, DIPIN,
    ES8311_ADDR, I2CSPEED
  };
  if (!unit_devlab::configureES8311(my_pins, codecPins, myWire)) {
    Serial.println("ERROR: pines ES8311 invalidos");
    return;
  }

  // Cambio clave: modo RXTX_MODE
  auto config = i2s_stream.defaultConfig(RXTX_MODE);
  config.copyFrom(audio_info);
  config.is_master = true;
  config.sd_active = false;
  config.buffer_size = FRAMES_PER_BLK * 4;  // 512 bytes exactos
  config.buffer_count = 8;                  // Mayor holgura contra desbordes RX/TX

  const bool stream_ok = i2s_stream.begin(config);
  Serial.printf("Inicio Codec + I2S (RXTX): %s\n", stream_ok ? "OK" : "ERROR");
  if (!stream_ok) return;

  // Reduce ringing en cables Dupont (5 mA en lugar de 20 mA)
  gpio_set_drive_capability((gpio_num_t)MCLKPIN, GPIO_DRIVE_CAP_0);
  gpio_set_drive_capability((gpio_num_t)BCLKPIN, GPIO_DRIVE_CAP_0);
  gpio_set_drive_capability((gpio_num_t)WSPIN, GPIO_DRIVE_CAP_0);
  gpio_set_drive_capability((gpio_num_t)DOPIN, GPIO_DRIVE_CAP_0);

  i2s_stream.setVolume(0.4f);
  i2s_stream.setMute(false);
  printCodecState();

  // Inicializa los 4 generadores
  sine_wave.begin(audio_info, TEST_FREQ);
  square_wave.begin(audio_info, TEST_FREQ);
  saw_wave.begin(audio_info, TEST_FREQ);
  pink_noise.begin(audio_info);
  sound_stream.begin(audio_info);

  // Precalentamiento (~55 bloques de 256 cuadros ≈ 640 ms a 22050 Hz)
  sound_stream.setInput(sine_wave);
  for (size_t b = 0; b < 55; ++b) {
    sound_stream.readBytes((uint8_t*)tx_chunk, sizeof(tx_chunk));
    i2s_stream.write((uint8_t*)tx_chunk, sizeof(tx_chunk));
    i2s_stream.readBytes((uint8_t*)rx_chunk, sizeof(rx_chunk));
  }
  flushSilence();
  audio_ready = true;
  Serial.println("Listo. Envia 'r' en el Monitor Serial para ejecutar un barrido.");
}

void loop() {
  if (!audio_ready) {
    delay(1000);
    return;
  }

  if (Serial.available()) {
    const char cmd = Serial.read();
    if (cmd == 'r' || cmd == 'R') {
      Serial.println("Esperando 1.5 s sin movimiento...");
      delay(2000);
      for (int k = 1; k <= 4; ++k) {
        Serial.printf("=== Corrida automatica %d/4 ===\n", k);
        runFullSweep();
        delay(1000);
      }
    }

    if (cmd == 'b' || cmd == 'B') {
      runBinarySweep();
    }
  }
}