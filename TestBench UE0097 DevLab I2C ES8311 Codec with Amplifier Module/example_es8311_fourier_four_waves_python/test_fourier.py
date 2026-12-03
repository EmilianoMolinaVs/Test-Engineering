#!/usr/bin/env python3
"""Banco de validacion acustica para codec ES8311 sobre Pulsar C5."""

import argparse
import json
import sys
import time
from datetime import datetime
from pathlib import Path

import matplotlib.pyplot as plt
import numpy as np
import serial

FFT_SIZE = 2048
BAND_MIN_HZ = 300.0
BAND_MAX_HZ = 8000.0
CLIP_THRESHOLD = 32700

PINK_BANDS = [
    ("300-800Hz", 300.0, 800.0),
    ("800-1600Hz", 800.0, 1600.0),
    ("1600-3200Hz", 1600.0, 3200.0),
    ("3200-5500Hz", 3200.0, 5500.0),
    ("5500-8000Hz", 5500.0, 8000.0),
]

DEFAULT_TOLERANCES = {
    "f0_tol_hz": 15.0,
    "rms_tol_db": 4.0,
    "sinad_drop_max_db": 6.0,      # Permite hasta 6 dB menos SINAD que el patron
    "thd_rise_max_db": 6.0,        # Permite hasta +6 dB mas distorsion que el patron
    "harmonic_tol_db": 4.5,        # Tolerancia +/- para armonicos activos
    "even_harmonic_max_rise_db": 8.0,  # En Cuadrada, H2/H4 solo deben mantenerse suprimidos
    "pink_band_tol_db": 4.0,       # Tolerancia +/- por banda relativa a RMS
}


def read_exact(ser: serial.Serial, nbytes: int) -> bytes:
    buf = bytearray()
    while len(buf) < nbytes:
        chunk = ser.read(nbytes - len(buf))
        if not chunk:
            raise TimeoutError(f"Timeout Serial: recibidos {len(buf)}/{nbytes} bytes")
        buf.extend(chunk)
    return bytes(buf)


def capture_sweep(ser: serial.Serial, timeout_s: float = 10.0) -> dict:
    waves = {}
    ser.reset_input_buffer()
    ser.write(b"b")
    ser.flush()

    deadline = time.monotonic() + timeout_s
    while True:
        if time.monotonic() > deadline:
            raise TimeoutError("Sin respuesta de la Pulsar C5 (esperando BEGIN_SWEEP)")
        line = ser.readline().decode("ascii", errors="ignore").strip()
        if line == "BEGIN_SWEEP":
            break

    while True:
        if time.monotonic() > deadline:
            raise TimeoutError("Timeout esperando END_SWEEP")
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
        samples = np.frombuffer(raw, dtype="<i2").copy()
        calc_sum = int(np.sum(samples.view(np.uint16), dtype=np.uint64) & 0xFFFFFFFF)
        if calc_sum != expected_sum:
            raise ValueError(f"Checksum invalido en {name}: {calc_sum} != {expected_sum}")

        waves[name] = (fs, samples)

    return waves


def analyze_wave(name: str, samples: np.ndarray, fs: int, nfft: int = FFT_SIZE) -> dict:
    x_raw = samples.astype(np.float64)
    peak_raw = int(np.max(np.abs(x_raw)))
    x = (x_raw - np.mean(x_raw)) / 32768.0

    rms = float(np.sqrt(np.mean(x ** 2)))
    rms_dbfs = float(20.0 * np.log10(rms + 1e-12))
    crest = float(np.max(np.abs(x)) / (rms + 1e-12))

    win = np.hanning(nfft)
    cg = float(np.sum(win))
    win_pow = float(np.sum(win ** 2))
    hop = nfft // 2

    acc_peak_pow = np.zeros(nfft // 2 + 1, dtype=np.float64)
    acc_rms_pow = np.zeros(nfft // 2 + 1, dtype=np.float64)
    count = 0

    for start in range(0, len(x) - nfft + 1, hop):
        seg = x[start:start + nfft] * win
        spec = np.abs(np.fft.rfft(seg))

        # Escala de pico (seno amplitud 1.0 = 0 dBFS) para graficado y armonicos
        amp_peak = spec / cg
        amp_peak[1:-1] *= 2.0
        acc_peak_pow += amp_peak ** 2

        # Escala de potencia RMS (Parseval: suma de bins = RMS^2) para bandas y SINAD
        p_rms = (spec ** 2) / (nfft * win_pow)
        p_rms[1:-1] *= 2.0
        acc_rms_pow += p_rms
        count += 1

    mean_peak_pow = acc_peak_pow / count
    mean_rms_pow = acc_rms_pow / count
    freqs = np.fft.rfftfreq(nfft, d=1.0 / fs)
    mag_db = 10.0 * np.log10(mean_peak_pow + 1e-12)

    min_bin = int(np.searchsorted(freqs, BAND_MIN_HZ))
    max_bin = int(np.searchsorted(freqs, BAND_MAX_HZ))
    k0 = int(np.argmax(mean_rms_pow[min_bin:max_bin])) + min_bin
    f0 = float(freqs[k0])
    p0_db = float(mag_db[k0])

    result = {
        "fs": fs,
        "peak_raw": peak_raw,
        "clipping": peak_raw >= CLIP_THRESHOLD,
        "rms_dbfs": rms_dbfs,
        "crest": crest,
        "freqs": freqs,
        "mag_db": mag_db,
        "mean_peak_pow": mean_peak_pow,
    }

    if name == "Sinusoidal":
        sig_slice = slice(max(min_bin, k0 - 2), min(max_bin, k0 + 3))
        sig_pow = float(np.sum(mean_rms_pow[sig_slice]))
        band_pow = float(np.sum(mean_rms_pow[min_bin:max_bin]))
        sinad_db = float(10.0 * np.log10(sig_pow / max(band_pow - sig_pow, 1e-12)))

        harm_pow = 0.0
        for h in (2, 3, 4, 5):
            kh = int(np.argmin(np.abs(freqs - h * f0)))
            harm_pow += float(np.sum(mean_rms_pow[max(0, kh - 1):min(len(mean_rms_pow), kh + 2)]))
        thd_db = float(10.0 * np.log10(harm_pow / max(sig_pow, 1e-12)))

        result["f0_hz"] = f0
        result["p0_dbfs"] = p0_db
        result["sinad_db"] = sinad_db
        result["thd_db"] = thd_db

    elif name in ("Cuadrada", "DienteSierra"):
        harmonics = {}
        for h in (2, 3, 4, 5):
            kh = int(np.argmin(np.abs(freqs - h * f0)))
            peak_h = float(np.max(mag_db[max(0, kh - 1):min(len(mag_db), kh + 2)]))
            harmonics[f"H{h}"] = peak_h - p0_db
        result["f0_hz"] = f0
        result["p0_dbfs"] = p0_db
        result["harmonics_rel_db"] = harmonics

    elif name == "RuidoRosa":
        bands = {}
        for label, lo, hi in PINK_BANDS:
            mask = (freqs >= lo) & (freqs < hi)
            band_pow = float(np.sum(mean_rms_pow[mask]))
            band_dbfs = 10.0 * np.log10(band_pow + 1e-12)
            bands[label] = float(band_dbfs - rms_dbfs)
        result["bands_rel_db"] = bands

    return result


def calibrate(port: str, baud: int, runs: int, pattern_path: Path, show_plot: bool):
    collected = {}
    sample_rate = None
    freqs_ref = None

    print(f"Conectando a {port} ({baud} bps) para calibrar con {runs} corridas...")
    with serial.Serial(port, baud, timeout=2) as ser:
        time.sleep(0.5)
        for r in range(1, runs + 1):
            print(f"  Corrida {r}/{runs}...", end=" ", flush=True)
            sweep = capture_sweep(ser)
            for name, (fs, samples) in sweep.items():
                metrics = analyze_wave(name, samples, fs)
                if metrics["clipping"]:
                    raise RuntimeError(
                        f"Clipping detectado en {name} (peak={metrics['peak_raw']}) durante corrida {r}. "
                        "Baja volumen o revisa alineacion antes de calibrar."
                    )
                collected.setdefault(name, []).append(metrics)
                sample_rate = fs
                freqs_ref = metrics["freqs"]
            print("OK")
            if r < runs:
                time.sleep(0.3)

    pattern = {
        "created_at": datetime.now().isoformat(timespec="seconds"),
        "runs": runs,
        "config": {
            "sample_rate": sample_rate,
            "fft_size": FFT_SIZE,
            "band_min_hz": BAND_MIN_HZ,
            "band_max_hz": BAND_MAX_HZ,
        },
        "tolerances": DEFAULT_TOLERANCES,
        "freqs_hz": [round(float(f), 2) for f in freqs_ref],
        "waves": {},
    }

    print("\n--- Resumen del patron generado ---")
    for name, items in collected.items():
        avg_pow = np.mean([it["mean_peak_pow"] for it in items], axis=0)
        avg_mag_db = 10.0 * np.log10(avg_pow + 1e-12)
        rms_vals = [it["rms_dbfs"] for it in items]

        entry = {
            "rms_dbfs": round(float(np.mean(rms_vals)), 3),
            "rms_std_db": round(float(np.std(rms_vals)), 3),
            "crest_mean": round(float(np.mean([it["crest"] for it in items])), 3),
            "spectrum_db": [round(float(v), 2) for v in avg_mag_db],
        }

        if name == "Sinusoidal":
            entry["f0_hz"] = round(float(np.mean([it["f0_hz"] for it in items])), 2)
            entry["sinad_db"] = round(float(np.mean([it["sinad_db"] for it in items])), 2)
            entry["thd_db"] = round(float(np.mean([it["thd_db"] for it in items])), 2)
            print(
                f"[{name:12s}] f0={entry['f0_hz']:.1f} Hz | RMS={entry['rms_dbfs']:.2f} "
                f"(std {entry['rms_std_db']:.2f}) dBFS | SINAD={entry['sinad_db']:.2f} dB | "
                f"THD={entry['thd_db']:.2f} dB"
            )

        elif name in ("Cuadrada", "DienteSierra"):
            entry["f0_hz"] = round(float(np.mean([it["f0_hz"] for it in items])), 2)
            entry["harmonics_rel_db"] = {
                h: round(float(np.mean([it["harmonics_rel_db"][h] for it in items])), 2)
                for h in ("H2", "H3", "H4", "H5")
            }
            h_str = ", ".join(f"{k}={v:+.1f}dB" for k, v in entry["harmonics_rel_db"].items())
            print(
                f"[{name:12s}] f0={entry['f0_hz']:.1f} Hz | RMS={entry['rms_dbfs']:.2f} "
                f"(std {entry['rms_std_db']:.2f}) dBFS | {h_str}"
            )

        elif name == "RuidoRosa":
            entry["bands_rel_db"] = {
                label: round(float(np.mean([it["bands_rel_db"][label] for it in items])), 2)
                for label, _, _ in PINK_BANDS
            }
            b_str = " | ".join(f"{k}:{v:+.1f}dB" for k, v in entry["bands_rel_db"].items())
            print(
                f"[{name:12s}] RMS={entry['rms_dbfs']:.2f} (std {entry['rms_std_db']:.2f}) dBFS | {b_str}"
            )

        pattern["waves"][name] = entry

    pattern_path.write_text(json.dumps(pattern, indent=2), encoding="utf-8")
    print(f"\nPatron guardado en: {pattern_path.resolve()}")

    if show_plot:
        fig, axes = plt.subplots(2, 2, figsize=(12, 7), sharex=True, sharey=True)
        freqs = np.array(pattern["freqs_hz"])
        for ax, (name, entry) in zip(axes.flat, pattern["waves"].items()):
            ax.plot(freqs, entry["spectrum_db"], color="#1f77b4", linewidth=1.2)
            ax.set_title(f"Patron: {name} (RMS {entry['rms_dbfs']:.1f} dBFS)")
            ax.set_xlim(0, 10000)
            ax.set_ylim(-100, 0)
            ax.grid(True, alpha=0.3)
        for ax in axes[1]:
            ax.set_xlabel("Frecuencia (Hz)")
        for ax in axes[:, 0]:
            ax.set_ylabel("Magnitud (dBFS)")
        fig.suptitle(f"Muestra Patron ES8311 ({runs} corridas promediadas)", fontweight="bold")
        plt.tight_layout()
        plt.show()


def evaluate_dut(pattern: dict, dut_metrics: dict) -> tuple[bool, dict]:
    tol = pattern["tolerances"]
    report = {}
    all_pass = True

    for name, ref in pattern["waves"].items():
        if name not in dut_metrics:
            report[name] = {"pass": False, "checks": [("Existencia", False, "Falta onda en captura")]}
            all_pass = False
            continue

        dut = dut_metrics[name]
        checks = []

        # 1. Clipping
        checks.append((
            "Sin clipping",
            not dut["clipping"],
            f"peak={dut['peak_raw']} (< {CLIP_THRESHOLD})",
        ))

        # 2. Nivel RMS
        rms_diff = dut["rms_dbfs"] - ref["rms_dbfs"]
        checks.append((
            "RMS (dBFS)",
            abs(rms_diff) <= tol["rms_tol_db"],
            f"{dut['rms_dbfs']:.2f} vs {ref['rms_dbfs']:.2f} (delta {rms_diff:+.2f} dB, lim +/-{tol['rms_tol_db']})",
        ))

        # 3. Metricas especificas por onda
        if name == "Sinusoidal":
            f0_diff = dut["f0_hz"] - ref["f0_hz"]
            checks.append((
                "Frecuencia f0",
                abs(f0_diff) <= tol["f0_tol_hz"],
                f"{dut['f0_hz']:.1f} Hz vs {ref['f0_hz']:.1f} Hz (delta {f0_diff:+.1f} Hz)",
            ))

            min_sinad = ref["sinad_db"] - tol["sinad_drop_max_db"]
            checks.append((
                "SINAD (300-8kHz)",
                dut["sinad_db"] >= min_sinad,
                f"{dut['sinad_db']:.2f} dB (min {min_sinad:.2f} dB)",
            ))

            max_thd = ref["thd_db"] + tol["thd_rise_max_db"]
            checks.append((
                "THD (H2-H5)",
                dut["thd_db"] <= max_thd,
                f"{dut['thd_db']:.2f} dB (max {max_thd:.2f} dB)",
            ))

        elif name in ("Cuadrada", "DienteSierra"):
            f0_diff = dut["f0_hz"] - ref["f0_hz"]
            checks.append((
                "Frecuencia f0",
                abs(f0_diff) <= tol["f0_tol_hz"],
                f"{dut['f0_hz']:.1f} Hz vs {ref['f0_hz']:.1f} Hz (delta {f0_diff:+.1f} Hz)",
            ))

            for h in ("H2", "H3", "H4", "H5"):
                val = dut["harmonics_rel_db"][h]
                ref_val = ref["harmonics_rel_db"][h]
                if name == "Cuadrada" and h in ("H2", "H4"):
                    limit = ref_val + tol["even_harmonic_max_rise_db"]
                    ok = val <= limit
                    detail = f"{val:+.1f} dB (supresion max {limit:+.1f} dB)"
                else:
                    diff = val - ref_val
                    ok = abs(diff) <= tol["harmonic_tol_db"]
                    detail = f"{val:+.1f} vs {ref_val:+.1f} dB (delta {diff:+.1f}, lim +/-{tol['harmonic_tol_db']})"
                checks.append((f"Armonico {h}", ok, detail))

        elif name == "RuidoRosa":
            for label, ref_val in ref["bands_rel_db"].items():
                val = dut["bands_rel_db"][label]
                diff = val - ref_val
                checks.append((
                    f"Banda {label}",
                    abs(diff) <= tol["pink_band_tol_db"],
                    f"{val:+.1f} vs {ref_val:+.1f} dB (delta {diff:+.1f}, lim +/-{tol['pink_band_tol_db']})",
                ))

        wave_pass = all(ok for _, ok, _ in checks)
        if not wave_pass:
            all_pass = False
        report[name] = {"pass": wave_pass, "checks": checks}

    return all_pass, report


def validate(
    port: str,
    baud: int,
    pattern_path: Path,
    dut_id: str | None,
    out_dir: Path | None,
    show_plot: bool,
) -> int:
    if not pattern_path.exists():
        print(f"ERROR: No existe el archivo patron '{pattern_path}'. Ejecuta --calibrar primero.")
        return 2

    pattern = json.loads(pattern_path.read_text(encoding="utf-8"))
    print(f"Capturando DUT en {port} ({baud} bps)...")

    with serial.Serial(port, baud, timeout=2) as ser:
        time.sleep(0.5)
        sweep = capture_sweep(ser)

    dut_metrics = {
        name: analyze_wave(name, samples, fs)
        for name, (fs, samples) in sweep.items()
    }

    all_pass, report = evaluate_dut(pattern, dut_metrics)
    verdict = "PASS" if all_pass else "FAIL"

    print("\n" + "=" * 78)
    header_dut = f" | DUT: {dut_id}" if dut_id else ""
    print(f"RESULTADO DE VALIDACION ES8311{header_dut}: >>> {verdict} <<<")
    print("=" * 78)

    for name, info in report.items():
        status = "PASS" if info["pass"] else "FAIL"
        print(f"\n[{name}] -> {status}")
        for metric_name, ok, detail in info["checks"]:
            tag = " OK " if ok else "FAIL"
            print(f"  [{tag}] {metric_name:18s}: {detail}")

    timestamp = datetime.now().strftime("%Y%m%d_%H%M%S")
    save_prefix = None
    if out_dir is not None:
        out_dir.mkdir(parents=True, exist_ok=True)
        slug = dut_id if dut_id else "dut"
        save_prefix = out_dir / f"{slug}_{timestamp}_{verdict}"
        json_report = {
            "timestamp": datetime.now().isoformat(timespec="seconds"),
            "dut_id": dut_id,
            "pattern_file": str(pattern_path),
            "verdict": verdict,
            "waves": {
                name: {
                    "pass": info["pass"],
                    "checks": [
                        {"metric": m, "pass": ok, "detail": d}
                        for m, ok, d in info["checks"]
                    ],
                }
                for name, info in report.items()
            },
        }
        save_prefix.with_suffix(".json").write_text(
            json.dumps(json_report, indent=2), encoding="utf-8"
        )
        print(f"\nReporte JSON guardado en: {save_prefix.with_suffix('.json')}")

    if show_plot or save_prefix is not None:
        fig, axes = plt.subplots(2, 2, figsize=(12, 7), sharex=True, sharey=True)
        ref_freqs = np.array(pattern["freqs_hz"])

        for ax, (name, ref_entry) in zip(axes.flat, pattern["waves"].items()):
            ax.plot(
                ref_freqs,
                ref_entry["spectrum_db"],
                color="#555555",
                linestyle="--",
                linewidth=1.0,
                alpha=0.8,
                label="Patron",
            )
            if name in dut_metrics:
                dut = dut_metrics[name]
                wave_ok = report[name]["pass"]
                color = "#1b9e77" if wave_ok else "#d95f02"
                ax.plot(
                    dut["freqs"],
                    dut["mag_db"],
                    color=color,
                    linewidth=1.1,
                    label=f"DUT ({'PASS' if wave_ok else 'FAIL'})",
                )
                ax.set_title(
                    f"{name} | DUT {dut['rms_dbfs']:.1f} vs Ref {ref_entry['rms_dbfs']:.1f} dBFS"
                )
            ax.set_xlim(0, 10000)
            ax.set_ylim(-100, 0)
            ax.grid(True, alpha=0.3)
            ax.legend(loc="upper right", fontsize=8)

        for ax in axes[1]:
            ax.set_xlabel("Frecuencia (Hz)")
        for ax in axes[:, 0]:
            ax.set_ylabel("Magnitud (dBFS)")

        title_color = "#1b7837" if all_pass else "#c51b7d"
        fig.suptitle(
            f"Validacion ES8311{header_dut} — {verdict}",
            fontsize=13,
            fontweight="bold",
            color=title_color,
        )
        plt.tight_layout()

        if save_prefix is not None:
            fig.savefig(save_prefix.with_suffix(".png"), dpi=150)
            print(f"Grafica PNG guardada en: {save_prefix.with_suffix('.png')}")
        if show_plot:
            plt.show()
        else:
            plt.close(fig)

    return 0 if all_pass else 1


def main():
    parser = argparse.ArgumentParser(description="Calibracion y validacion FFT de codecs ES8311")
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--calibrar", action="store_true", help="Genera patron_es8311.json promediando corridas")
    mode.add_argument("--validar", action="store_true", help="Evalua un DUT contra el archivo patron")

    parser.add_argument("--puerto", default="COM5", help="Puerto serial de la Pulsar C5 (default: COM5)")
    parser.add_argument("--baud", type=int, default=921600, help="Baudrate serial (default: 921600)")
    parser.add_argument("--patron", type=Path, default=Path("patron_es8311.json"), help="Ruta del archivo patron JSON")
    parser.add_argument("--corridas", type=int, default=5, help="Numero de corridas para --calibrar (default: 5)")
    parser.add_argument("--dut", default=None, help="Identificador o numero de serie del DUT en --validar")
    parser.add_argument("--guardar", type=Path, default=None, help="Carpeta para guardar reporte JSON y grafica PNG")
    parser.add_argument("--no-plot", action="store_true", help="No abre ventana grafica (util en modo automatico)")

    args = parser.parse_args()

    try:
        if args.calibrar:
            calibrate(args.puerto, args.baud, args.corridas, args.patron, show_plot=not args.no_plot)
            sys.exit(0)
        else:
            rc = validate(
                args.puerto,
                args.baud,
                args.patron,
                args.dut,
                args.guardar,
                show_plot=not args.no_plot,
            )
            sys.exit(rc)
    except Exception as exc:
        print(f"\nERROR: {exc}", file=sys.stderr)
        sys.exit(2)


if __name__ == "__main__":
    main()