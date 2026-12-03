# Banco de Pruebas Acústico (FFT) — Códec ES8311 + Pulsar C5

Sistema de validación funcional de extremo a extremo (*acoustic loopback*) para tarjetas basadas en el códec de audio **ES8311** utilizando una **Pulsar C5 (ESP32-C5)** y análisis espectral en Python (`test_fourier.py`).

En una sola secuencia Full-Duplex (`RXTX`), el banco reproduce cuatro señales de referencia por la bocina, las captura simultáneamente con el micrófono del códec y compara la firma espectral (FFT promediada con ventana Hann) contra una muestra patrón calibrada para emitir un veredicto automático **PASS / FAIL**.

---

## Arquitectura del banco

1. **Firmware en Pulsar C5 (Arduino IDE):**
   - Opera el bus I2S en modo Full-Duplex (`22050 Hz`, 16 bits, estéreo con micrófono mono duplicado en L/R).
   - Fija `ALC = OFF` (`0x18 = 0x00`), ganancia PGA fija (`0x14 = 0x1A`), búfer DMA alineado a 512 bytes y *drive strength* reducido (`5 mA`) para evitar errores de bit y desbordes.
   - Emite 4 señales secuenciales con frecuencia fundamental exacta de **`1378.125 Hz`** (`22050 / 16`, 16 muestras por ciclo exactas para eliminar *aliasing* y *spectral leakage* en FFT de 2048 puntos):
     - **Sinusoidal:** valida reloj I2S ($f_0$), ganancia nominal, SINAD y distorsión armónica (THD).
     - **Cuadrada:** valida respuesta de armónicos impares (`H3`, `H5`) y supresión de pares (`H2`, `H4`).
     - **DienteSierra:** valida respuesta continua de armónicos pares e impares (`H2–H5`).
     - **RuidoRosa:** valida la curva de respuesta en frecuencia en 5 bandas (`300 Hz` a `8000 Hz`).

2. **Software de análisis (`test_fourier.py`):**
   - Recibe las 8192 muestras (~371 ms) de cada onda en formato binario por USB-Serial (`921600 bps`) validando integridad con *checksum*.
   - Aplica FFT promediada tipo Welch (`N = 2048`, ventana Hann, 50% traslape) con normalización dual (amplitud pico para armónicos y potencia RMS por Parseval para SINAD/THD y bandas de ruido).
   - Genera y almacena el patrón en JSON (`--calibrar`) o evalúa un DUT con reporte en consola, JSON y gráfica superpuesta (`--validar`).

---

## Hardware y conexiones

### Pines Pulsar C5 ↔ ES8311

| Señal | GPIO Pulsar C5 | Pin ES8311 | Función |
|---|---|---|---|
| `SDA` | `GPIO 1` | `SDA` | Bus I2C de control (`0x18`, 200 kHz) |
| `SCL` | `GPIO 6` | `SCL` | Reloj I2C |
| `MCLK` | `GPIO 10` | `MCLK` | Reloj maestro (`256 × fs`) |
| `BCLK` | `GPIO 27` | `SCLK / BCLK` | Reloj de bits I2S |
| `WS` | `GPIO 7` | `LRCK / WS` | Selector de palabra (L/R) |
| `TX` (`DOPIN`) | `GPIO 26` | `SDIN` | Datos de audio hacia el DAC / bocina |
| `RX` (`DIPIN`) | `GPIO 24` | `SDOUT` | Datos de audio desde el ADC / micrófono |
| Alimentación | `3V3` / `GND` | `3V3` / `GND` | Alimentación y tierra común |

### Montaje mecánico recomendado

- Mantener una **distancia fija y rígida de ~3 cm** entre la bocina y el micrófono.
- Evitar tocar la estructura o generar ruido impulsivo durante el barrido (~3 segundos).
- Para entorno de producción, encerrar el acoplamiento en una cámara pequeña con espuma acústica para estabilizar el piso de ruido ambiental.

---

## Requisitos

### Firmware (Arduino IDE)
- Soporte para placa **ESP32-C5 / Pulsar C5**.
- Librerías `DevLab_Codec_ES` y `DevLab_I2SCodecStream` (basadas en `arduino-audio-tools`).

### Host PC (Python 3.10+)

```bash
pip install pyserial numpy matplotlib
```

---

## Protocolo Serial del Firmware (`921600 bps`)

Cierra el Monitor Serial de Arduino IDE antes de ejecutar `test_fourier.py`.

| Comando | Uso | Respuesta de la Pulsar C5 |
|---|---|---|
| `r` | Diagnóstico manual en Monitor Serial | Ejecuta barrido e imprime `Peak`, `RMS`, `Crest`, `L!=R` e `IOerr` en texto |
| `b` | Captura automatizada desde Python | Envía trama binaria de las 4 ondas con cabecera y *checksum* |

Estructura de la trama binaria (`b`):

```text
BEGIN_SWEEP
WAVE,<nombre>,<num_muestras>,<sample_rate>\n
<num_muestras * 2 bytes PCM int16 little-endian>
ENDWAVE,<checksum_uint32>\n
... (repetido para las 4 ondas) ...
END_SWEEP
```

---

## Uso de `test_fourier.py`

### 1. Calibrar muestra patrón

Coloca un códec ES8311 bueno conocido en el fixture y ejecuta varias corridas para generar `patron_es8311.json`:

```bash
python test_fourier.py --calibrar --puerto COM5 --corridas 5
```

### 2. Validar un dispositivo (DUT) con gráfica interactiva

```bash
python test_fourier.py --validar --puerto COM5 --dut ES8311_001
```

### 3. Validación automatizada (sin ventana, guardando evidencia)

Guarda un reporte `.json` y una gráfica comparativa `.png` (DUT vs. patrón) dentro de la carpeta indicada:

```bash
python test_fourier.py --validar --puerto COM5 --dut ES8311_001 --guardar reportes --no-plot
```

### Argumentos disponibles

| Argumento | Descripción | Valor por defecto |
|---|---|---|
| `--calibrar` | Modo calibración: promedia corridas y crea el JSON patrón | *(requerido o `--validar`)* |
| `--validar` | Modo validación: evalúa un DUT contra el archivo patrón | *(requerido o `--calibrar`)* |
| `--puerto` | Puerto serial de la Pulsar C5 (ej. `COM5`, `/dev/ttyACM0`) | `COM5` |
| `--baud` | Velocidad del puerto serial | `921600` |
| `--patron` | Ruta del archivo JSON patrón | `patron_es8311.json` |
| `--corridas` | Cantidad de barridos a promediar en `--calibrar` | `5` |
| `--dut` | Identificador o número de serie de la unidad bajo prueba | `None` |
| `--guardar` | Carpeta de salida para guardar `<dut>_<fecha>_<veredicto>.json/.png` | `None` |
| `--no-plot` | Desactiva la ventana gráfica de Matplotlib | `False` |

### Códigos de salida (integración con scripts o agentes de prueba)

| Código | Significado |
|---|---|
| `0` | Calibración exitosa o validación **PASS** |
| `1` | Validación **FAIL** (al menos una métrica fuera de tolerancia) |
| `2` | Error de ejecución (puerto ocupado, timeout, *checksum* inválido, *clipping* al calibrar o falta de archivo patrón) |

---

## Criterios de evaluación (Pass / Fail)

Las tolerancias por defecto se guardan dentro del bloque `"tolerances"` de `patron_es8311.json` y pueden ajustarse sin modificar el código Python tras caracterizar un lote inicial de unidades buenas:

| Métrica | Onda(s) | Tolerancia por defecto | Qué falla detecta |
|---|---|---|---|
| **Sin clipping** | Todas | `Peak < 32700` | Saturación del ADC/PGA o presión acústica excesiva |
| **Nivel RMS** | Todas | `±4.0 dB` vs. patrón | Bocina o micrófono desconectado/débil, mala soldadura |
| **Frecuencia $f_0$** | Sinusoidal, Cuadrada, Sierra | `±15.0 Hz` (~1.4 bins) | Error en relojes I2S (`MCLK`/`BCLK`) o divisores del ES8311 |
| **SINAD (`300–8000 Hz`)** | Sinusoidal | Caída máx. `-6.0 dB` | Ruido eléctrico, interferencia digital o piso de ruido alto |
| **THD (`H2–H5`)** | Sinusoidal | Aumento máx. `+6.0 dB` | Distorsión no lineal del DAC, amplificador o cono dañado |
| **Armónicos activos** | Cuadrada (`H3, H5`) y Sierra (`H2–H5`) | `±4.5 dB` relativos a $f_0$ | Pérdida de ancho de banda o deformación de onda |
| **Supresión de pares** | Cuadrada (`H2, H4`) | Aumento máx. `+8.0 dB` | Asimetría o distorsión severa de onda cuadrada |