// Paso 1: Reproduccion de 4 ondas + captura de microfono en modo Full-Duplex (RXTX)
// Placa: Pulsar C5 (ESP32-C5) + Codec ES8311
#include <DevLab_Codec_ES.h>
#include <DevLab_I2SCodecStream.h>
#include <math.h>
#include <string.h>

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
constexpr size_t FRAMES_PER_BLK = 256;  // ~11.6 ms por bloque a 22050 Hz
constexpr size_t SETTLE_BLOCKS = 25;    // ~290 ms antes de capturar cada onda
constexpr size_t CAPTURE_BLOCKS = 32;   // 32 * 256 = 8192 muestras (~371 ms)
constexpr size_t SILENCE_BLOCKS = 15;   // ~174 ms para vaciar DMA RX viejo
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
  const byte addresses[] = { 0x09, 0x0A, 0x0E, 0x12, 0x14, 0x17, 0x31, 0x32, 0xFD, 0xFE };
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

void captureAndInspectWave(SoundGenerator<int16_t>& wave, const char* name) {
  sound_stream.setInput(wave);

  // Fase 1: Estabilizar bocina y descartar transitorio inicial
  for (size_t b = 0; b < SETTLE_BLOCKS; ++b) {
    sound_stream.readBytes((uint8_t*)tx_chunk, sizeof(tx_chunk));
    i2s_stream.write((uint8_t*)tx_chunk, sizeof(tx_chunk));
    i2s_stream.readBytes((uint8_t*)rx_chunk, sizeof(rx_chunk));
  }

  // Fase 2: Captura sincronizada TX/RX y medicion en ambos canales (L y R)
  size_t idx = 0;
  int32_t peak_l = 0, peak_r = 0;
  int64_t sum_sq_l = 0, sum_sq_r = 0;

  for (size_t b = 0; b < CAPTURE_BLOCKS; ++b) {
    sound_stream.readBytes((uint8_t*)tx_chunk, sizeof(tx_chunk));
    i2s_stream.write((uint8_t*)tx_chunk, sizeof(tx_chunk));
    i2s_stream.readBytes((uint8_t*)rx_chunk, sizeof(rx_chunk));

    for (size_t i = 0; i < FRAMES_PER_BLK; ++i) {
      const int32_t sample_l = rx_chunk[2 * i];
      const int32_t sample_r = rx_chunk[2 * i + 1];

      const int32_t abs_l = abs(sample_l);
      const int32_t abs_r = abs(sample_r);
      if (abs_l > peak_l) peak_l = abs_l;
      if (abs_r > peak_r) peak_r = abs_r;

      sum_sq_l += (int64_t)sample_l * sample_l;
      sum_sq_r += (int64_t)sample_r * sample_r;

      // Guarda el canal seleccionado para el paso 2 (FFT / envio por Serial)
      rx_capture[idx++] = (MIC_CHANNEL == 0) ? (int16_t)sample_l : (int16_t)sample_r;
    }
  }

  // Fase 3: Silenciar salida antes de usar Serial
  flushSilence();

  const float rms_l = sqrtf((float)sum_sq_l / (float)CAPTURE_SAMPLES);
  const float rms_r = sqrtf((float)sum_sq_r / (float)CAPTURE_SAMPLES);

  const float crest = (rms_l > 0.0f) ? ((float)peak_l / rms_l) : 0.0f;
  Serial.printf("[%-12s] Peak: %5ld | RMS: %7.1f | Crest: %.2f\n",
                name, (long)peak_l, rms_l, crest);
}

void runFullSweep() {
  Serial.println("\n--- Iniciando barrido de 4 ondas (RXTX) ---");
  flushSilence();
  for (size_t i = 0; i < NUM_WAVES; ++i) {
    captureAndInspectWave(*waves[i], wave_names[i]);
    delay(150);  // Pausa breve entre ondas
  }
  Serial.println("--- Barrido finalizado ---\n");
}

void setup() {
  Serial.begin(115200);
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

  const bool stream_ok = i2s_stream.begin(config);
  Serial.printf("Inicio Codec + I2S (RXTX): %s\n", stream_ok ? "OK" : "ERROR");
  if (!stream_ok) return;

  i2s_stream.setVolume(0.4f);
  i2s_stream.setMute(false);
  printCodecState();

  // Inicializa los 4 generadores
  sine_wave.begin(audio_info, 1000.0f);
  square_wave.begin(audio_info, 1000.0f);
  saw_wave.begin(audio_info, 1000.0f);
  pink_noise.begin(audio_info);
  sound_stream.begin(audio_info);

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
      runFullSweep();
    }
  }
}