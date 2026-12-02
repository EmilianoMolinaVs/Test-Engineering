// Audio output test with ESP32-WROOM or ESP32-C6 and the ES8311 codec.
#include <DevLab_Codec_ES.h>
#include <DevLab_I2SCodecStream.h>

#define SDAPIN 1
#define SCLPIN 6
#define MCLKPIN 10
#define BCLKPIN 27
#define WSPIN 7
#define DOPIN 26  // ESP32-C6 output -> ES8311 DIN

#define I2CSPEED 200000
#define ES8311_ADDR 0x18
#define DIPIN 24  // I2S input is unused

AudioInfo audio_info(44100, 2, 16);
SineWaveGenerator<int16_t> sine_wave(14000);
SquareWaveGenerator<int16_t> square_wave(4500);
SawToothGenerator<int16_t> saw_wave(5000);
PinkNoiseGenerator<int16_t> pink_noise(6000);
SoundGenerator<int16_t>* waves[] = { &sine_wave, &square_wave, &saw_wave, &pink_noise };
const char* wave_names[] = { "Sinusoidal", "Cuadrada", "Diente de Sierra", "Ruido Rosa" };
GeneratedSoundStream<int16_t> sound_stream(sine_wave);
DriverPins my_pins;
AudioBoard audio_board(AudioDriverES8311, my_pins);
I2SCodecStream i2s_out_stream(audio_board);
StreamCopy copier(i2s_out_stream, sound_stream);
TwoWire myWire(0);

bool audio_ready = false;

void checkCodecI2C() {
  myWire.beginTransmission(ES8311_ADDR);
  const byte result = myWire.endTransmission();
  Serial.printf("I2C ES8311 (0x%02X): %s (code %u)\n",
                ES8311_ADDR, result == 0 ? "OK" : "no response", result);

  if (result != 0) {
    Serial.print("Other detected I2C addresses:");
    bool found = false;
    for (byte address = 1; address < 127; ++address) {
      myWire.beginTransmission(address);
      if (myWire.endTransmission() == 0) {
        Serial.printf(" 0x%02X", address);
        found = true;
      }
    }
    if (!found) Serial.print(" none");
    Serial.println();
  }
}

int readCodecRegister(byte address) {
  myWire.beginTransmission(ES8311_ADDR);
  myWire.write(address);
  if (myWire.endTransmission(false) != 0) return -1;
  if (myWire.requestFrom((uint8_t)ES8311_ADDR, (uint8_t)1) != 1) return -1;
  return myWire.read();
}

void printCodecState() {
  const byte addresses[] = { 0x09, 0x12, 0x31, 0x32, 0xFD, 0xFE };
  Serial.print("ES8311 registers:");
  for (byte address : addresses) {
    const int value = readCodecRegister(address);
    if (value < 0) {
      Serial.printf(" %02X=ERROR", address);
    } else {
      Serial.printf(" %02X=%02X", address, value);
    }
  }
  Serial.println();
}

void setup() {
  Serial.begin(115200);
  AudioLogger::instance().begin(Serial, AudioLogger::Warning);
  AudioDriverLogger.begin(Serial, AudioDriverLogLevel::Warning);
  delay(2000);

  Serial.println("Starting ES8311 test...");
  const unit_devlab::ES8311Pinout codecPins{
    SDAPIN, SCLPIN, MCLKPIN, BCLKPIN, WSPIN, DOPIN, DIPIN,
    ES8311_ADDR, I2CSPEED
  };
  if (!unit_devlab::configureES8311(my_pins, codecPins, myWire)) {
    Serial.println("ERROR: invalid ES8311 pins or pins already registered");
    return;
  }

  auto config = i2s_out_stream.defaultConfig(TX_MODE);
  config.copyFrom(audio_info);
  config.is_master = true;
  config.sd_active = false;

  // I2SCodecStream initializes the pins, codec, and I2S bus.
  const bool stream_ok = i2s_out_stream.begin(config);
  Serial.printf("Codec and I2S startup: %s\n", stream_ok ? "OK" : "ERROR");
  checkCodecI2C();
  if (!stream_ok) return;

  const bool volume_ok = i2s_out_stream.setVolume(0.3f);
  const bool unmute_ok = i2s_out_stream.setMute(false);
  Serial.printf("Volume 70%%: %s, unmute: %s\n",
                volume_ok ? "OK" : "ERROR", unmute_ok ? "OK" : "ERROR");
  printCodecState();

  if (!sound_stream.begin(audio_info)) {
    Serial.println("Sine wave generator: ERROR");
    return;
  }
  sine_wave.setFrequency(N_B4);  // 493.88 Hz
  sine_wave.begin(audio_info, N_B4);
  square_wave.begin(audio_info, N_B4);
  saw_wave.begin(audio_info, N_B4);
  pink_noise.begin(audio_info);
  sound_stream.begin(audio_info);
  audio_ready = true;
  Serial.println("Sine wave generator: OK");
}

void loop() {
  if (!audio_ready) {
    delay(1000);
    return;
  }

  static size_t current_wave = 0;
  static unsigned long last_switch = millis();

  copier.copy();

  if (millis() - last_switch >= 2000) {
    current_wave = (current_wave + 1) % 4;
    sound_stream.setInput(*waves[current_wave]);
    Serial.printf("Onda activa: %s\n", wave_names[current_wave]);
    last_switch = millis();
  }
}
