import time
import numpy as np
import serial
import matplotlib.pyplot as plt

PORT = "COM23"        # Ajusta al puerto de tu Pulsar C5
BAUD = 921600
FFT_SIZE = 2048


def read_exact(ser: serial.Serial, nbytes: int) -> bytes:
    buf = bytearray()
    while len(buf) < nbytes:
        chunk = ser.read(nbytes - len(buf))
        if not chunk:
            raise TimeoutError(f"Timeout Serial: recibidos {len(buf)}/{nbytes} bytes")
        buf.extend(chunk)
    return bytes(buf)


def capture_sweep(port: str, baud: int) -> dict:
    waves = {}
    with serial.Serial(port, baud, timeout=5) as ser:
        time.sleep(0.3)
        ser.reset_input_buffer()
        ser.write(b"b")

        while True:
            line = ser.readline().decode("ascii", errors="ignore").strip()
            if line == "BEGIN_SWEEP":
                break
            if not line:
                raise TimeoutError("Sin respuesta de la Pulsar C5 (esperando BEGIN_SWEEP)")

        while True:
            line = ser.readline().decode("ascii", errors="ignore").strip()
            if line == "END_SWEEP":
                break
            if not line.startswith("WAVE,"):
                continue

            _, name, n_str, fs_str = line.split(",")
            n_samples, fs = int(n_str), int(fs_str)
            raw = read_exact(ser, n_samples * 2)

            end_line = ser.readline().decode("ascii", errors="ignore").strip()
            if not end_line.startswith("ENDWAVE,"):
                raise ValueError(f"Trama incompleta en {name}: {end_line!r}")

            expected_sum = int(end_line.split(",")[1])
            samples = np.frombuffer(raw, dtype="<i2")
            calc_sum = int(np.sum(samples.view(np.uint16), dtype=np.uint64) & 0xFFFFFFFF)
            if calc_sum != expected_sum:
                raise ValueError(f"Checksum invalido en {name}: {calc_sum} != {expected_sum}")

            waves[name] = (fs, samples)
    return waves


def welch_fft_dbfs(samples: np.ndarray, fs: int, nfft: int = FFT_SIZE):
    x = samples.astype(np.float64)
    x = (x - np.mean(x)) / 32768.0  # Quita offset DC y normaliza a escala completa

    rms_dbfs = 20.0 * np.log10(np.sqrt(np.mean(x ** 2)) + 1e-12)
    win = np.hanning(nfft)
    cg = np.sum(win)
    hop = nfft // 2

    acc_pow = np.zeros(nfft // 2 + 1, dtype=np.float64)
    count = 0
    for start in range(0, len(x) - nfft + 1, hop):
        seg = x[start:start + nfft] * win
        amp = np.abs(np.fft.rfft(seg)) / cg
        amp[1:-1] *= 2.0
        acc_pow += amp ** 2
        count += 1

    mean_pow = acc_pow / count
    freqs = np.fft.rfftfreq(nfft, d=1.0 / fs)
    mag_db = 10.0 * np.log10(mean_pow + 1e-12)
    return freqs, mag_db, mean_pow, rms_dbfs

PINK_BANDS = [
    (300, 800),
    (800, 1600),
    (1600, 3200),
    (3200, 5500),
    (5500, 8000),
]

def inspect_metrics(name: str, freqs: np.ndarray, mag_db: np.ndarray, mean_pow: np.ndarray, rms_dbfs: float):
    min_bin = int(np.searchsorted(freqs, 300.0))
    max_bin = int(np.searchsorted(freqs, 8000.0))
    k0 = int(np.argmax(mean_pow[min_bin:max_bin])) + min_bin
    f0 = freqs[k0]
    p0_db = mag_db[k0]

    print(f"\n[{name}] RMS: {rms_dbfs:6.2f} dBFS | Pico f0: {f0:7.1f} Hz ({p0_db:6.2f} dBFS)")

    if name == "Sinusoidal":
        sig_slice = slice(max(min_bin, k0 - 2), min(max_bin, k0 + 3))
        sig_pow = np.sum(mean_pow[sig_slice])
        band_pow = np.sum(mean_pow[min_bin:max_bin])
        sinad_band = 10.0 * np.log10(sig_pow / max(band_pow - sig_pow, 1e-12))

        harm_pow = 0.0
        for h in (2, 3, 4, 5):
            kh = int(np.argmin(np.abs(freqs - h * f0)))
            harm_pow += np.sum(mean_pow[max(0, kh - 1):min(len(mean_pow), kh + 2)])
        thd_db = 10.0 * np.log10(harm_pow / max(sig_pow, 1e-12))
        print(f"   SINAD (300-8000 Hz): {sinad_band:5.2f} dB | THD (H2-H5): {thd_db:6.2f} dB")

    elif name in ("Cuadrada", "DienteSierra"):
        rel = []
        for h in (2, 3, 4, 5):
            kh = int(np.argmin(np.abs(freqs - h * f0)))
            peak_h = np.max(mag_db[max(0, kh - 1):min(len(mag_db), kh + 2)])
            rel.append(f"H{h}={peak_h - p0_db:+.1f} dB")
        print("   Armonicos relativos a f0:", ", ".join(rel))

    elif name == "RuidoRosa":
        bands_str = []
        for lo, hi in PINK_BANDS:
            mask = (freqs >= lo) & (freqs < hi)
            band_db = 10.0 * np.log10(np.sum(mean_pow[mask]) + 1e-12)
            bands_str.append(f"{lo}-{hi}Hz:{band_db - rms_dbfs:+.1f}dB")
        print("   Bandas (rel. a RMS):", " | ".join(bands_str))

def main():
    waves = capture_sweep(PORT, BAUD)
    fig, axes = plt.subplots(2, 2, figsize=(12, 7), sharex=True, sharey=True)

    for ax, (name, (fs, samples)) in zip(axes.flat, waves.items()):
        freqs, mag_db, mean_pow, rms_dbfs = welch_fft_dbfs(samples, fs)
        inspect_metrics(name, freqs, mag_db, mean_pow, rms_dbfs)

        ax.plot(freqs, mag_db, linewidth=1.1)
        ax.set_title(f"{name} (RMS {rms_dbfs:.1f} dBFS)")
        ax.set_xlim(0, 10000)
        ax.set_ylim(-100, 0)
        ax.grid(True, alpha=0.3)

    for ax in axes[1]:
        ax.set_xlabel("Frecuencia (Hz)")
    for ax in axes[:, 0]:
        ax.set_ylabel("Magnitud (dBFS)")

    plt.tight_layout()
    plt.show()


if __name__ == "__main__":
    main()