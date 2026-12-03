# Banco de Validación Acústica (FFT) — DevLab ES8311 (UE0097) + Pulsar C5

Sistema de pruebas funcionales de extremo a extremo (*acoustic loopback*) para producción y diagnóstico del módulo **DevLab I2C ES8311 Codec with Amplifier Module (UE0097)** utilizando una **Pulsar C5 (ESP32-C5)** como controlador de hardware, un servicio puente en Python con motor FFT y una interfaz web en React/TypeScript.

En una sola secuencia Full-Duplex (`RXTX`), el sistema reproduce cuatro señales de referencia por la bocina, captura el audio con el micrófono del dispositivo bajo prueba (**DUT**), calcula su firma espectral por FFT promediada (Welch) y la compara contra una muestra patrón seleccionable para emitir un veredicto automático **PASS / FAIL** con herramientas integradas para aislar fallas entre salida (**Speaker / TX**) y entrada (**Micrófono / RX**).

---

## 1. Arquitectura general y papel de cada componente

Para evitar conflictos de acceso exclusivo al puerto COM del sistema operativo, el frontend **nunca accede directamente al puerto serial**. La comunicación sigue una arquitectura de tres capas desacopladas:

```text
┌──────────────────────────────────────────────────────────────────────┐
│  Frontend de Producción (ES8311Validator.tsx · React + TS)           │
│  • Selección de puerto COM, DUT ID y muestra patrón por ambiente     │
│  • Gráficas FFT comparativas (SVG) + Modal de Diagnóstico de Fallos  │
│  • Botones de aislamiento TX/RX y reproducción de audio en PC        │
└─────────────────────────────────┬────────────────────────────────────┘
                                  │ WebSocket JSON (ws://localhost:8766)
                                  ▼
┌──────────────────────────────────────────────────────────────────────┐
│  Backend Local Python (ws_es8311_server.py + test_fourier.py)        │
│  • Dueño exclusivo del puerto COM (protegido con asyncio.Lock)       │
│  • Gestión de múltiples patrones (./patrones/*.json)                 │
│  • Motor DSP Welch FFT, evaluación PASS/FAIL y evidencia (/reportes) │
└─────────────────────────────────┬────────────────────────────────────┘
                                  │ USB-Serial 921,600 bps (trama mixta)
                                  ▼
┌──────────────────────────────────────────────────────────────────────┐
│  Firmware Pulsar C5 (ESP32-C5 · Arduino IDE)                         │
│  • Bus I2S Full-Duplex (RXTX) a 22,050 Hz / 16 bits + Control I2C    │
│  • Síntesis en tiempo real de 4 ondas + pruebas aisladas TX / RX     │
└─────────────────────────────────┬────────────────────────────────────┘
                                  │ I2C (0x18) + I2S (MCLK/BCLK/WS/TX/RX)
                                  ▼
                     [ DUT: Módulo ES8311 + NS4150B ]
```

### Estructura de archivos y responsabilidades

| Archivo / Carpeta | Tecnología | Rol principal |
| :--- | :--- | :--- |
| `firmware_pulsar_c5.ino` | C++ / Arduino IDE (ESP32-C5) | Inicializa el ES8311, sintetiza las 4 ondas en tiempo real, ejecuta la captura Full-Duplex por DMA y atiende comandos seriales de barrido y diagnóstico (`r`, `b`, `s`, `m`) |
| `test_fourier.py` | Python (`numpy`, `pyserial`, `matplotlib`) | Motor DSP central (Welch FFT, normalización dual pico/Parseval y evaluación de tolerancias). Se importa desde el servidor WebSocket y también funciona por línea de comandos (CLI) |
| `ws_es8311_server.py` | Python (`websockets`, `asyncio`) | Servidor puente local en `ws://127.0.0.1:8766`. Administra el puerto COM, los patrones múltiples, el progreso en vivo, los reportes JSON y las pruebas aisladas de bocina/micrófono |
| `ES8311Validator.tsx` | React + TypeScript + Tailwind | Interfaz gráfica de producción: control de pruebas, creación/gestión de patrones, 4 gráficas espectrales y modal de diagnóstico de fallos |
| `patrones/*.json` | JSON | Biblioteca de muestras patrón por ambiente (ej. `silencio.json`, `laboratorio.json`), cada una con su espectro promedio, notas y tolerancias |
| `patron_es8311.json` | JSON *(opcional / legado)* | Patrón base en la carpeta raíz. Si existe, el servidor lo detecta automáticamente como patrón de solo lectura desde la UI |
| `reportes/*.json` | JSON | Evidencia automática de trazabilidad por número de serie (`<dut>_<fecha>_<PASS|FAIL>.json`) |

---

## 2. Papel detallado del firmware de la Pulsar C5

El firmware no calcula la FFT ni almacena audios pregrabados; su función es garantizar **determinismo temporal y eléctrico** en la captura I2S para que las variaciones medidas correspondan al DUT y no a errores de bus.

### Parámetros críticos de operación
* **Formato I2S Full-Duplex (`RXTX_MODE`):** `22,050 Hz`, 16 bits con signo (`int16_t`), 2 canales entrelazados (el ADC mono del ES8311 entrega la misma muestra en L y R).
* **Frecuencia coherente (`TEST_FREQ = 22050 / 16 = 1378.125 Hz`):** Fija exactamente 16 muestras por ciclo. Esto sitúa la fundamental cerca de la resonancia eficiente de la bocina (~1.3 kHz), elimina las "faldas" de *aliasing* en cuadrada/sierra y alinea `H1`–`H5` exactamente sobre bins enteros de la FFT de 2048 puntos (`128, 256, 384, 512, 640`).
* **Ganancia fija sin compensación automática:** Al iniciar se fuerza el registro **`0x18 = 0x00` (`ALC = OFF`)**, ganancia PGA fija (`0x14 = 0x1A`), volumen ADC (`0x17 = 0xBF`) y volumen DAC al `40%` (`setVolume(0.4f)`). Desactivar el ALC es obligatorio para que el códec no oculte bocinas o micrófonos débiles subiendo la ganancia por su cuenta.
* **Integridad DMA y señal eléctrica:**
  * Tamaño de bloque alineado exactamente a un búfer DMA de **512 bytes** (`FRAMES_PER_BLK = 128`, `buffer_count = 8`).
  * Funciones `writeExactTX()` y `readExactRX()` para impedir lecturas/escrituras parciales que desfasen canales L/R.
  * *Drive strength* reducido a **5 mA** (`GPIO_DRIVE_CAP_0`) en `MCLK`, `BCLK`, `WS` y `DOPIN` para minimizar *ringing* y errores de bit en arneses o cables Dupont.
* **Estabilización y limpieza:** Incluye un precalentamiento al inicio (`setup()`), `50` bloques de estabilización descartados (`SETTLE_BLOCKS`, ~290 ms) al inicio de cada onda, `64` bloques de captura (`8,192` muestras = ~371 ms) y `30` bloques de silencio (`flushSilence()`, ~174 ms) antes de transmitir por Serial.

### Señales sintetizadas en tiempo real

| Generador (`arduino-audio-tools`) | Nombre en trama | Amplitud (`int16_t`) | Frecuencia | Qué valida en el DUT |
| :--- | :--- | :---: | :---: | :--- |
| `SineWaveGenerator` | `Sinusoidal` | `6000` (18.3%) | `1378.125 Hz` | Exactitud de reloj I2S (`f0`), ganancia nominal, SINAD y distorsión armónica (THD) |
| `SquareWaveGenerator` | `Cuadrada` | `3600` (11.0%) | `1378.125 Hz` | Respuesta de armónicos impares (`H3`, `H5`) y supresión de armónicos pares (`H2`, `H4`) |
| `SawToothGenerator` | `DienteSierra` | `5000` (15.3%) | `1378.125 Hz` | Respuesta continua de todos los armónicos (`H2` a `H5`) en frecuencias medias y altas |
| `PinkNoiseGenerator` | `RuidoRosa` | `15000` (45.8%) | Banda ancha (`1/f`) | Curva continua de respuesta acústica en 5 bandas (`300 Hz` a `8000 Hz`) |

### Comandos seriales del firmware (`921,600 bps`)

| Comando | Modo | Acción de la Pulsar C5 | Uso principal |
| :---: | :--- | :--- | :--- |
| `'r'` | Texto ASCII | Ejecuta barrido de 4 ondas e imprime `Peak`, `RMS`, `Crest`, `L!=R` e `IOerr` | Depuración rápida desde el Monitor Serial de Arduino IDE |
| `'b'` | Binario + Checksum | Ejecuta barrido Full-Duplex y envía las 4 capturas crudas (`8,192` muestras c/u) | Validación y calibración automática desde `ws_es8311_server.py` / `test_fourier.py` |
| `'s'` | Solo TX (Speaker) | Reproduce tono sinusoidal limpio de `1378.125 Hz` durante ~1.5 s y responde `SPEAKER_OK` | Aislar fallas de DAC, amplificador NS4150B y bocina desde el modal de fallos |
| `'m'` | Solo RX (Micrófono) | Mantiene TX en silencio (`0x0000`), graba ~1.5 s (`32,768` muestras) del micrófono y envía trama PCM + checksum | Aislar fallas de micrófono, PGA y ADC desde el modal de fallos |

---

## 3. Hardware, conexiones y montaje

### Pinout Pulsar C5 ↔ Módulo ES8311

| Señal | GPIO Pulsar C5 | Pin ES8311 | Notas técnicas |
| :--- | :---: | :--- | :--- |
| `SDA` | `GPIO 1` | `SDA` | Bus I2C de control (`0x18`, `200 kHz`) |
| `SCL` | `GPIO 6` | `SCL` | Reloj I2C |
| `MCLK` | `GPIO 10` | `MCLK` | Reloj maestro (`256 × fs` = `5.6448 MHz`) |
| `BCLK` | `GPIO 27` | `SCLK / BCLK` | Reloj de bits I2S |
| `WS` | `GPIO 7` | `LRCK / WS` | Selector de canal L/R (`22.05 kHz`) |
| `TX` (`DOPIN`) | `GPIO 26` | `SDIN` | Datos Pulsar C5 → DAC / bocina *(no confundir con GPIO 24)* |
| `RX` (`DIPIN`) | `GPIO 24` | `SDOUT` | Datos ADC / micrófono → Pulsar C5 |
| Alimentación | `3V3` / `GND` | `3V3` / `GND` | Usar tierra común corta y firme |

### Requisitos mecánicos del fixture
* Mantener una **distancia fija y rígida de ~3 cm** entre bocina y micrófono (una variación de apenas 4 mm cambia ~2 dB la ganancia acústica).
* Evitar golpes en la mesa o ruidos impulsivos durante el barrido (~3 segundos).
* En piso de producción ruidoso, utilizar una pequeña caja con espuma acústica para estabilizar el SINAD y la banda grave (`300–800 Hz`).
* **Cambio físico de DUT:** Si se intercambian módulos ES8311 sin reiniciar la Pulsar C5, es necesario presionar reset en la Pulsar C5 (o incorporar una rutina de reinicialización I2C al inicio de cada disparo) para que el códec recién montado cargue sus registros (`ALC=OFF`, `PGA`, `I2S`).

---

## 4. Instalación y configuración

### A. Firmware (Arduino IDE)
1. Instalar el soporte de placas **ESP32-C5 / Pulsar C5**.
2. Instalar las librerías `DevLab_Codec_ES` y `DevLab_I2SCodecStream` (basadas en `arduino-audio-tools`).
3. Verificar que `Serial.begin(921600)` y los pines de la tabla anterior estén activos en el `.ino`.
4. Compilar, cargar en la Pulsar C5 y **cerrar el Monitor Serial** antes de usar el servidor Python.

### B. Backend Python (`ws_es8311_server.py` + `test_fourier.py`)
Requiere **Python 3.10 o superior**. Coloca `ws_es8311_server.py` y `test_fourier.py` en la **misma carpeta** e instala las dependencias:

```bash
pip install pyserial numpy matplotlib websockets
```

Inicia el servidor puente local:

```bash
python ws_es8311_server.py
```

Salida esperada en consola:
```text
Servidor WebSocket ES8311 escuchando en ws://127.0.0.1:8766
```

> **Convivencia con otros módulos DevLab:** Este servicio usa el puerto **`8766`** para no interferir con el monitor PDM en vivo (`ws://localhost:8765`).

### C. Frontend (`ES8311Validator.tsx`)
1. Copia `ES8311Validator.tsx` dentro de las rutas/páginas de tu plataforma React + TypeScript + Tailwind CSS.
2. Verifica que la constante `WS_URL` coincida con el puerto del backend:
   ```ts
   const WS_URL = 'ws://localhost:8766';
   ```
3. No requiere librerías externas de graficado: los 4 espectros FFT se renderizan en SVG nativo y el audio de diagnóstico utiliza `AudioContext` del navegador.

---

## 5. Guía de uso de la interfaz de producción

### 1. Conexión inicial
* Al abrir la página, el indicador superior derecho debe mostrarse en verde: **`• SOCKET ONLINE`**.
* Si aparece **`• OFFLINE`**, confirma que `python ws_es8311_server.py` esté corriendo y haz clic en **Reconectar**.
* Selecciona el **Puerto COM** de la Pulsar C5 (usa el botón **`↻`** si conectaste la placa después de abrir la ventana).

### 2. Gestión de muestras patrón por ambiente
Puedes almacenar múltiples referencias según las condiciones acústicas del sitio (por ejemplo: `Silencio`, `Laboratorio`, `Cámara acústica`, `Línea 1`):
1. Coloca un módulo ES8311 bueno conocido (unidad dorada) en el fixture.
2. Haz clic en **`+ Nuevo patrón`** en la sección *Muestra Patrón*.
3. Asigna un **Nombre del patrón**, agrega **Notas** opcionales (ej. *"Cámara cerrada 3 cm"*) y define las **Corridas a promediar** (recomendado: `5`).
4. Presiona **Grabar patrón**. El archivo se guardará en `patrones/<nombre>.json` y quedará seleccionado automáticamente.
5. Para borrar un patrón de usuario, selecciónalo y haz clic en **`✕`** (el patrón legado `patron_es8311.json` está protegido contra borrado accidental).

### 3. Validación de un DUT
1. Selecciona en **Muestra Patrón** el perfil correspondiente al ambiente actual.
2. *(Opcional)* Escanea o escribe el **ID / Serie del DUT** (ej. `ES8311_042`). Si queda vacío, el sistema usa `SIN-ID` para pantalla y `dut` para el nombre de archivo; **las mediciones siempre se toman en vivo de la Pulsar C5**.
3. Marca la casilla **Guardar evidencia JSON automática en /reportes** si deseas conservar registro de trazabilidad del lote.
4. Presiona el botón circular **`VALIDAR`** (o `Enter` desde el campo de ID).
5. Interpreta el resultado:
   * **PASS (verde):** Todas las métricas de las 4 ondas están dentro de tolerancia. Se muestran las 4 gráficas comparativas (**línea punteada = Patrón**, **línea verde = DUT**).
   * **FAIL (rojo):** Se abre automáticamente la **ventana de Diagnóstico de Fallos** con el resumen filtrado y las herramientas de seccionamiento TX/RX. Puedes cerrarla con **Ver gráficas ✕** para inspeccionar los espectros y reabrirla con el botón rojo **Abrir diagnóstico de fallos**.

### 4. Uso alternativo por línea de comandos (`test_fourier.py`)
Si necesitas ejecutar pruebas sin navegador o integrarlas a un script externo:

```bash
# Calibrar patrón base (5 corridas)
python test_fourier.py --calibrar --puerto COM5 --corridas 5

# Validar DUT mostrando ventana gráfica de Matplotlib
python test_fourier.py --validar --puerto COM5 --dut ES8311_001

# Validar sin ventana gráfica guardando JSON + PNG en /reportes
python test_fourier.py --validar --puerto COM5 --dut ES8311_001 --guardar reportes --no-plot
```

Códigos de retorno de CLI: `0` = PASS / Calibración OK, `1` = FAIL, `2` = Error de ejecución (COM, timeout, checksum o clipping).

---

## 6. Protocolo de comunicación

### Tramas binarias Serial (Pulsar C5 ↔ Python a `921,600 bps`)

* **Barrido completo (`'b'`):**
  ```text
  BEGIN_SWEEP\n
  WAVE,<Sinusoidal|Cuadrada|DienteSierra|RuidoRosa>,8192,22050\n
  <16,384 bytes crudos PCM int16 little-endian>
  ENDWAVE,<checksum_uint32>\n
  ... (4 ondas) ...
  END_SWEEP\n
  ```
* **Prueba de speaker (`'s'`):** Reproduce tono ~1.5 s y responde `SPEAKER_OK\n`.
* **Prueba de micrófono (`'m'`):**
  ```text
  BEGIN_MIC,<num_muestras>,22050\n
  <num_muestras * 2 bytes PCM int16 little-endian>
  END_MIC,<checksum_uint32>\n
  ```

### Contrato JSON WebSocket (`ws://localhost:8766`)

| Dirección | Comando / Tipo | Ejemplo de payload |
| :--- | :--- | :--- |
| Front → Python | `list_state` | `{"cmd": "list_state"}` |
| Front → Python | `validate` | `{"cmd": "validate", "port": "COM5", "baud": 921600, "pattern_id": "laboratorio", "dut_id": "ES8311_042", "save_report": true}` |
| Front → Python | `calibrate` | `{"cmd": "calibrate", "port": "COM5", "baud": 921600, "pattern_name": "Silencio", "runs": 5, "notes": "3 cm"}` |
| Front → Python | `delete_pattern` | `{"cmd": "delete_pattern", "pattern_id": "laboratorio"}` |
| Front → Python | `test_speaker` | `{"cmd": "test_speaker", "port": "COM5", "baud": 921600}` |
| Front → Python | `test_mic` | `{"cmd": "test_mic", "port": "COM5", "baud": 921600}` |
| Python → Front | `state` / `progress` / `result` / `speaker_result` / `mic_result` / `error` | Estado de puertos/patrones, barra de avance, veredicto + espectros, o captura de micrófono (envolvente + PCM Base64) |

---

## 7. Criterios de evaluación DSP y ajuste de tolerancias

El motor `test_fourier.py` remueve el offset DC, normaliza a escala completa (`[-1, +1]`), divide cada captura en 7 bloques de `2048` muestras con ventana **Hann** y `50%` de traslape (resolución `10.77 Hz/bin`) y calcula dos escalas simultáneas: **amplitud pico** (para graficado y altura de armónicos) y **potencia RMS por Parseval** (para integrar bandas de Ruido Rosa, SINAD y THD sin sesgo de ventana).

### Tabla de criterios PASS / FAIL

| Métrica | Onda(s) | Tolerancia por defecto | Falla que detecta |
| :--- | :--- | :--- | :--- |
| **Sin clipping** | Todas | `Peak < 32700` | Saturación del ADC/PGA, exceso de volumen o presión acústica |
| **Nivel RMS (dBFS)** | Todas | `±4.0 dB` vs. patrón | Bocina o micrófono desconectado/débil, soldadura fría |
| **Frecuencia $f_0$** | Sinusoidal, Cuadrada, Sierra | `±15.0 Hz` (~1.4 bins) | Error en relojes I2S (`MCLK`/`BCLK`) o divisores del ES8311 |
| **SINAD (`300–8000 Hz`)** | Sinusoidal | Caída máx. `-6.0 dB` | Ruido eléctrico, interferencia digital I2S o piso ambiental alto |
| **THD (`H2–H5`)** | Sinusoidal | Aumento máx. `+6.0 dB` | Distorsión no lineal del DAC, amplificador NS4150B o cono dañado |
| **Armónicos activos** | Cuadrada (`H3, H5`) y Sierra (`H2–H5`) | `±4.5 dB` relativos a $f_0$ | Pérdida de respuesta en agudos o deformación de señal |
| **Supresión de pares** | Cuadrada (`H2, H4`) | Aumento máx. `+8.0 dB` | Asimetría de semiciclos o distorsión severa |
| **Energía por bandas** | RuidoRosa (`300-800`, `800-1600`, `1600-3200`, `3200-5500`, `5500-8000 Hz`) | `±4.0 dB` relativos a RMS | Puerto de micrófono obstruido, filtro dañado o resonancias anómalas |

### Cómo ajustar tolerancias por ambiente
Cada archivo en `patrones/<nombre>.json` guarda su propio bloque `"tolerances"` editable sin modificar código Python:

```json
"tolerances": {
  "f0_tol_hz": 15.0,
  "rms_tol_db": 4.0,
  "sinad_drop_max_db": 6.0,
  "thd_rise_max_db": 6.0,
  "harmonic_tol_db": 6.0,
  "even_harmonic_max_rise_db": 8.0,
  "pink_band_tol_db": 4.0
}
```

* **En ambientes ruidosos (laboratorio/taller):** Las métricas más sensibles al ruido externo son `sinad_drop_max_db` (puedes relajarla a `8.0–10.0 dB`), `even_harmonic_max_rise_db` y la banda `300-800Hz` de `RuidoRosa`. Evita abrir `harmonic_tol_db` por encima de `6.0–7.0 dB` para no dejar pasar bocinas con respuesta pobre en agudos.

---

## 8. Diagnóstico y seccionamiento de fallos

### Paso 1: Usar el Modal de Diagnóstico de Fallos
Cuando una unidad resulta **`FAIL`**, la prueba en lazo cerrado indica que algo falló en la cadena, pero no distingue automáticamente si el defecto está en la salida o en la entrada. Dentro del modal emergente:

1. **Revisa la lista de métricas fallidas** (onda, métrica y desviación exacta).
2. Haz clic en **`Reproducir en Speaker`** (envía `'s'`):
   * **Se escucha tono limpio de ~1.5 s:** La etapa TX (I2S `DOPIN` → DAC → NS4150B → Bocina) funciona. El fallo está en la etapa de captura (micrófono/ADC/RX).
   * **No suena o suena distorsionado/cortado:** Falla en etapa TX, alimentación del amplificador, soldadura de bocina o línea `SDIN` (`GPIO 26`).
3. Haz clic en **`Tomar muestras de Audio`** (envía `'m'`) y **habla o aplaude cerca del micrófono** durante ~1.5 s:
   * Observa el indicador (`SEÑAL DETECTADA` / `SIN SEÑAL / MUDO` / `SATURADO`), los valores `Peak` / `RMS` y la gráfica de envolvente.
   * Presiona **`▶ Escuchar en PC`** para reproducir en tus audífonos/bocinas de la PC exactamente lo que grabó el micrófono del DUT y detectar zumbidos, estática o microfonía muerta.

### Paso 2: Matriz rápida de resolución de problemas

| Síntoma / Error | Causa probable | Acción correctiva |
| :--- | :--- | :--- |
| **`• OFFLINE`** en el frontend | El servidor Python no está corriendo o cambió de puerto | Ejecuta `python ws_es8311_server.py` y verifica `ws://localhost:8766` |
| **Error al abrir puerto COM / Acceso denegado** | El Monitor Serial de Arduino IDE u otro script tiene abierto el COM | Cierra el Monitor Serial o cualquier terminal usando ese puerto |
| **`Timeout esperando BEGIN_SWEEP` / `SPEAKER_OK` / `BEGIN_MIC`** | Puerto COM equivocado, baudrate distinto a `921600`, o firmware viejo sin comandos `'s'`/`'m'` | Confirma el COM de la Pulsar C5 y vuelve a flashear el firmware actualizado |
| **`Checksum invalido`** | Ruido en cable USB o pérdida de bytes en enlace serial | Cambia de cable/puerto USB y evita hubs sin alimentación |
| **Speaker OK (`'s'`) + Mic `SIN SEÑAL / MUDO` (`'m'`)** | Línea `SDOUT` (`GPIO 24`) abierta, micrófono dañado o ADC en mute (`reg 0x17=00`) | Revisa continuidad en `GPIO 24`, soldadura del micrófono y registros I2C del ES8311 |
| **Falla `RMS` muy bajo en las 4 ondas (ambos TX/RX responden)** | Distancia del fixture alterada (>3 cm), obstrucción física o cambio de patrón incorrecto | Verifica posición mecánica y que el patrón seleccionado corresponda al ambiente |
| **Falla `SINAD` con `THD` sano** | Ruido ambiental elevado, fuente ruidosa o interferencia digital | Repite en silencio/cámara acústica o cambia al patrón de `Laboratorio` |
| **Falla `THD` alto o `Sin clipping` (`Peak >= 32700`)** | Bocina dañada, presión acústica excesiva o volumen demasiado alto | Aleja ligeramente el transductor (~3 cm) y valida en otra unidad buena |
| **Falla `Frecuencia f0`** | Relojes I2S desconfigurados o error de divisores en ES8311 | Verifica líneas `MCLK` (`GPIO 10`), `BCLK` (`GPIO 27`) y `WS` (`GPIO 7`) |
| **`L!=R > 0` al diagnosticar con `'r'` en Monitor Serial** | Error físico de bit / *ringing* en líneas I2S | Acorta cables, confirma `GPIO_DRIVE_CAP_0` (5 mA) o agrega resistencia serie de `100 Ω` en `MCLK`/`BCLK` |

### Paso 3: Referencia de registros I2C del ES8311 (comando `'r'` / arranque)
Al reiniciar la Pulsar C5 con el Monitor Serial a `921,600 bps`, una inicialización sana del códec debe mostrar valores equivalentes a:

```text
ES8311 regs: 09=0C 0A=0C 0E=02 12=00 14=1A 15=40 16=24 17=BF 18=00 1C=6A 31=00 32=A9 FD=83 FE=11
```

| Registro | Valor esperado | Significado |
| :---: | :---: | :--- |
| `0xFD`, `0xFE` | `83`, `11` | Identificador de chip ES8311 (confirma comunicación I2C en `0x18`) |
| `0x09`, `0x0A` | `0C`, `0C` | Formato I2S estándar de 16 bits en DAC y ADC |
| `0x0E` | `02` | Etapa analógica ADC y PGA encendidos |
| `0x12`, `0x31` | `00`, `00` | DAC encendido y sin mute |
| `0x14`, `0x17` | `1A`, `BF` | Ganancia fija del PGA y volumen digital del ADC (`0 dB`; si es `00`, el ADC está silenciado) |
| `0x18` | `00` | **ALC desactivado** (indispensable para pruebas repetibles) |
| `0x32` | `A9` | Volumen DAC configurado (~40%) |