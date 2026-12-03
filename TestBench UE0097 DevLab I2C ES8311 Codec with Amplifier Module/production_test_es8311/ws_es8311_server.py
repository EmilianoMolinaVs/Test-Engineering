#!/usr/bin/env python3
"""
ws_es8311_server.py - Servidor WebSocket local para validacion ES8311 en produccion.

Soporta multiples muestras patron almacenadas en ./patrones/*.json (ademas de
detectar patron_es8311.json en raiz por compatibilidad).

Requisitos:
    pip install pyserial numpy matplotlib websockets
"""

import numpy as np
import serial
from serial.tools import list_ports
import websockets
import asyncio
import json
import re
import time
from datetime import datetime
from pathlib import Path
from typing import Callable

import test_fourier as tf
import base64

HOST = "127.0.0.1"
PORT_WS = 8766
DEFAULT_BAUD = 921600
PATTERNS_DIR = Path("patrones")
LEGACY_PATTERN_PATH = Path("patron_es8311.json")
REPORTS_DIR = Path("reportes")
MAX_PLOT_HZ = 10000.0
EXPECTED_WAVES = 4

serial_lock = asyncio.Lock()

def run_speaker_test_sync(
    port: str,
    baud: int,
    on_progress: Callable[[str, int, str], None],
) -> dict:
    on_progress("speaker", 20, f"Enviando tono de prueba al speaker ({port})...")
    with serial.Serial(port, baud, timeout=2) as ser:
        time.sleep(0.4)
        ser.reset_input_buffer()
        ser.write(b"s")
        ser.flush()

        deadline = time.monotonic() + 8.0
        while True:
            if time.monotonic() > deadline:
                raise TimeoutError("Timeout esperando confirmacion SPEAKER_OK de la Pulsar C5.")
            line = ser.readline().decode("ascii", errors="ignore").strip()
            if line == "SPEAKER_OK":
                break

    on_progress("done", 100, "Tono de speaker finalizado.")
    return {
        "type": "speaker_result",
        "ok": True,
        "message": "Tono de 1378 Hz reproducido (~1.5 s). Confirma si se escuchó limpio en el Target.",
    }


def run_mic_test_sync(
    port: str,
    baud: int,
    on_progress: Callable[[str, int, str], None],
) -> dict:
    on_progress("mic", 15, "Grabando micrófono del Target (~1.5 s)... Habla o aplaude cerca.")
    with serial.Serial(port, baud, timeout=2) as ser:
        time.sleep(0.4)
        ser.reset_input_buffer()
        ser.write(b"m")
        ser.flush()

        deadline = time.monotonic() + 10.0
        n_samples = 0
        fs = 22050
        while True:
            if time.monotonic() > deadline:
                raise TimeoutError("Timeout esperando BEGIN_MIC de la Pulsar C5.")
            line = ser.readline().decode("ascii", errors="ignore").strip()
            if line.startswith("BEGIN_MIC,"):
                _, n_str, fs_str = line.split(",")
                n_samples, fs = int(n_str), int(fs_str)
                break

        on_progress("mic", 65, f"Transfiriendo {n_samples} muestras PCM...")
        raw = tf.read_exact(ser, n_samples * 2)

        end_line = ser.readline().decode("ascii", errors="ignore").strip()
        if not end_line.startswith("END_MIC,"):
            raise ValueError(f"Trama de microfono incompleta: {end_line!r}")

        expected_sum = int(end_line.split(",")[1])
        samples = np.frombuffer(raw, dtype="<i2").copy()
        calc_sum = int(np.sum(samples.view(np.uint16), dtype=np.uint64) & 0xFFFFFFFF)
        if calc_sum != expected_sum:
            raise ValueError(f"Checksum invalido en microfono: {calc_sum} != {expected_sum}")

    x = samples.astype(np.float64)
    peak_raw = int(np.max(np.abs(x)))
    x_norm = (x - np.mean(x)) / 32768.0
    rms_dbfs = float(20.0 * np.log10(np.sqrt(np.mean(x_norm ** 2)) + 1e-12))

    # Mini forma de onda (120 barras de pico normalizado) para visualizar rapido en el modal
    bins = 120
    chunk_len = max(1, len(x_norm) // bins)
    waveform = [
        round(float(np.max(np.abs(x_norm[i * chunk_len : (i + 1) * chunk_len]))), 3)
        for i in range(bins)
    ]

    on_progress("done", 100, "Captura de micrófono lista.")
    return {
        "type": "mic_result",
        "sample_rate": fs,
        "num_samples": n_samples,
        "duration_s": round(n_samples / fs, 2),
        "peak_raw": peak_raw,
        "rms_dbfs": round(rms_dbfs, 2),
        "clipping": peak_raw >= tf.CLIP_THRESHOLD,
        "is_silent": peak_raw < 80 or rms_dbfs < -65.0,
        "waveform": waveform,
        "audio_pcm16_b64": base64.b64encode(raw).decode("ascii"),
    }

def slugify_name(name: str) -> str:
    """Convierte un nombre legible en un identificador seguro de archivo."""
    clean = name.strip().lower()
    replacements = {
        "á": "a", "é": "e", "í": "i", "ó": "o", "ú": "u", "ñ": "n", "ü": "u"
    }
    for src, dst in replacements.items():
        clean = clean.replace(src, dst)
    slug = re.sub(r"[^a-z0-9_-]+", "_", clean).strip("_")
    return slug


def resolve_pattern_path(pattern_id: str) -> Path:
    """Resuelve un pattern_id a su archivo JSON evitando rutas fuera de carpeta."""
    if pattern_id == "__legacy__":
        return LEGACY_PATTERN_PATH

    safe_id = slugify_name(pattern_id)
    if not safe_id:
        raise ValueError("Identificador de patron invalido.")
    return PATTERNS_DIR / f"{safe_id}.json"


def get_available_ports() -> list[dict]:
    return [
        {
            "device": p.device,
            "description": p.description or p.device,
        }
        for p in sorted(list_ports.comports(), key=lambda x: x.device)
    ]


def _read_pattern_meta(path: Path, pattern_id: str, fallback_name: str) -> dict | None:
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
        return {
            "id": pattern_id,
            "name": data.get("pattern_name") or fallback_name,
            "filename": str(path),
            "created_at": data.get("created_at"),
            "runs": data.get("runs", 0),
            "notes": data.get("notes", ""),
            "is_legacy": pattern_id == "__legacy__",
        }
    except Exception:
        return None


def list_patterns() -> list[dict]:
    """Lista todos los patrones en ./patrones/ y patron_es8311.json si existe."""
    PATTERNS_DIR.mkdir(parents=True, exist_ok=True)
    items: list[dict] = []

    if LEGACY_PATTERN_PATH.exists():
        meta = _read_pattern_meta(LEGACY_PATTERN_PATH, "__legacy__", "Patrón base (patron_es8311)")
        if meta:
            items.append(meta)

    for path in sorted(PATTERNS_DIR.glob("*.json"), key=lambda p: p.name.lower()):
        meta = _read_pattern_meta(path, path.stem, path.stem)
        if meta:
            items.append(meta)

    return items


def capture_sweep_streaming(
    ser: serial.Serial,
    on_progress: Callable[[str, int, str], None] | None = None,
    timeout_s: float = 12.0,
) -> dict:
    """Ejecuta el protocolo binario 'b' reportando avance por cada onda recibida."""
    waves = {}
    ser.reset_input_buffer()
    ser.write(b"b")
    ser.flush()

    if on_progress:
        on_progress("init", 10, "Esperando respuesta de Pulsar C5...")

    deadline = time.monotonic() + timeout_s
    while True:
        if time.monotonic() > deadline:
            raise TimeoutError("Sin respuesta de la Pulsar C5 (esperando BEGIN_SWEEP)")
        line = ser.readline().decode("ascii", errors="ignore").strip()
        if line == "BEGIN_SWEEP":
            break

    received_count = 0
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

        if on_progress:
            pct = 15 + int((received_count / EXPECTED_WAVES) * 65)
            on_progress(name, pct, f"Recibiendo onda: {name}...")

        raw = tf.read_exact(ser, n_samples * 2)

        end_line = ser.readline().decode("ascii", errors="ignore").strip()
        if not end_line.startswith("ENDWAVE,"):
            raise ValueError(f"Trama incompleta en {name}: {end_line!r}")

        expected_sum = int(end_line.split(",")[1])
        samples = np.frombuffer(raw, dtype="<i2").copy()
        calc_sum = int(np.sum(samples.view(np.uint16), dtype=np.uint64) & 0xFFFFFFFF)
        if calc_sum != expected_sum:
            raise ValueError(f"Checksum invalido en {name}: {calc_sum} != {expected_sum}")

        waves[name] = (fs, samples)
        received_count += 1

    return waves


def run_validation_sync(
    port: str,
    baud: int,
    pattern_id: str,
    dut_id: str,
    save_report: bool,
    on_progress: Callable[[str, int, str], None],
) -> dict:
    pattern_path = resolve_pattern_path(pattern_id)
    if not pattern_path.exists():
        raise FileNotFoundError(
            f"No existe el archivo patron seleccionado ({pattern_path.name})."
        )

    pattern = json.loads(pattern_path.read_text(encoding="utf-8"))
    pattern_name = pattern.get("pattern_name") or pattern_path.stem

    on_progress("connect", 5, f"Abriendo puerto {port} ({baud} bps)...")
    with serial.Serial(port, baud, timeout=2) as ser:
        time.sleep(0.4)
        sweep = capture_sweep_streaming(ser, on_progress=on_progress)

    on_progress("fft", 85, f"Evaluando FFT contra '{pattern_name}'...")
    dut_metrics = {
        name: tf.analyze_wave(name, samples, fs)
        for name, (fs, samples) in sweep.items()
    }

    all_pass, report = tf.evaluate_dut(pattern, dut_metrics)
    verdict = "PASS" if all_pass else "FAIL"
    now_iso = datetime.now().isoformat(timespec="seconds")

    ref_freqs = np.array(pattern["freqs_hz"], dtype=np.float64)
    freq_mask = ref_freqs <= MAX_PLOT_HZ
    freqs_out = [round(float(f), 1) for f in ref_freqs[freq_mask]]

    waves_payload = {}
    for name, ref_entry in pattern["waves"].items():
        info = report[name]
        dut = dut_metrics.get(name)
        ref_spec = np.array(ref_entry["spectrum_db"], dtype=np.float64)[freq_mask]
        dut_spec = (
            dut["mag_db"][: len(ref_freqs)][freq_mask] if dut is not None else []
        )

        waves_payload[name] = {
            "pass": info["pass"],
            "dut_rms_dbfs": round(float(dut["rms_dbfs"]), 2) if dut else None,
            "ref_rms_dbfs": round(float(ref_entry["rms_dbfs"]), 2),
            "peak_raw": int(dut["peak_raw"]) if dut else 0,
            "checks": [
                {"metric": m, "pass": bool(ok), "detail": d}
                for m, ok, d in info["checks"]
            ],
            "ref_spectrum_db": [round(float(v), 1) for v in ref_spec],
            "dut_spectrum_db": [round(float(v), 1) for v in dut_spec],
        }

    saved_file = None
    if save_report:
        REPORTS_DIR.mkdir(parents=True, exist_ok=True)
        stamp = datetime.now().strftime("%Y%m%d_%H%M%S")
        slug = slugify_name(dut_id) or "dut"
        out_path = REPORTS_DIR / f"{slug}_{stamp}_{verdict}.json"
        audit_json = {
            "timestamp": now_iso,
            "dut_id": dut_id or None,
            "port": port,
            "pattern_id": pattern_id,
            "pattern_name": pattern_name,
            "pattern_file": str(pattern_path),
            "verdict": verdict,
            "waves": {
                w: {
                    "pass": data["pass"],
                    "dut_rms_dbfs": data["dut_rms_dbfs"],
                    "ref_rms_dbfs": data["ref_rms_dbfs"],
                    "checks": data["checks"],
                }
                for w, data in waves_payload.items()
            },
        }
        out_path.write_text(json.dumps(audit_json, indent=2), encoding="utf-8")
        saved_file = str(out_path)

    on_progress("done", 100, f"Validacion finalizada: {verdict}")

    return {
        "type": "result",
        "timestamp": now_iso,
        "dut_id": dut_id or "SIN-ID",
        "port": port,
        "pattern_id": pattern_id,
        "pattern_name": pattern_name,
        "verdict": verdict,
        "saved_report": saved_file,
        "freqs_hz": freqs_out,
        "waves": waves_payload,
    }


def run_calibration_sync(
    port: str,
    baud: int,
    pattern_name: str,
    runs: int,
    notes: str,
    on_progress: Callable[[str, int, str], None],
) -> dict:
    clean_name = pattern_name.strip()
    slug = slugify_name(clean_name)
    if not slug:
        raise ValueError("Asigna un nombre valido para la muestra patron (ej. 'Silencio' o 'Laboratorio').")

    PATTERNS_DIR.mkdir(parents=True, exist_ok=True)
    out_path = PATTERNS_DIR / f"{slug}.json"

    collected = {}
    sample_rate = None
    freqs_ref = None

    on_progress("connect", 5, f"Conectando a {port} para grabar '{clean_name}'...")
    with serial.Serial(port, baud, timeout=2) as ser:
        time.sleep(0.5)
        for r in range(1, runs + 1):
            pct = 10 + int(((r - 1) / runs) * 80)
            on_progress("calibrate", pct, f"Grabando '{clean_name}': corrida {r}/{runs}...")
            sweep = capture_sweep_streaming(ser)
            for name, (fs, samples) in sweep.items():
                metrics = tf.analyze_wave(name, samples, fs)
                if metrics["clipping"]:
                    raise RuntimeError(
                        f"Clipping detectado en {name} (peak={metrics['peak_raw']}) en corrida {r}."
                    )
                collected.setdefault(name, []).append(metrics)
                sample_rate = fs
                freqs_ref = metrics["freqs"]
            if r < runs:
                time.sleep(0.3)

    pattern = {
        "pattern_name": clean_name,
        "notes": notes.strip(),
        "created_at": datetime.now().isoformat(timespec="seconds"),
        "runs": runs,
        "config": {
            "sample_rate": sample_rate,
            "fft_size": tf.FFT_SIZE,
            "band_min_hz": tf.BAND_MIN_HZ,
            "band_max_hz": tf.BAND_MAX_HZ,
        },
        "tolerances": tf.DEFAULT_TOLERANCES,
        "freqs_hz": [round(float(f), 2) for f in freqs_ref],
        "waves": {},
    }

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
        elif name in ("Cuadrada", "DienteSierra"):
            entry["f0_hz"] = round(float(np.mean([it["f0_hz"] for it in items])), 2)
            entry["harmonics_rel_db"] = {
                h: round(float(np.mean([it["harmonics_rel_db"][h] for it in items])), 2)
                for h in ("H2", "H3", "H4", "H5")
            }
        elif name == "RuidoRosa":
            entry["bands_rel_db"] = {
                label: round(float(np.mean([it["bands_rel_db"][label] for it in items])), 2)
                for label, _, _ in tf.PINK_BANDS
            }

        pattern["waves"][name] = entry

    out_path.write_text(json.dumps(pattern, indent=2), encoding="utf-8")
    on_progress("done", 100, f"Patron '{clean_name}' guardado.")

    return {
        "type": "calibrated",
        "created_id": slug,
        "patterns": list_patterns(),
        "message": f"Patrón '{clean_name}' guardado en {out_path} ({runs} corridas).",
    }


async def send_json(ws, payload: dict) -> None:
    await ws.send(json.dumps(payload))


async def send_state(ws) -> None:
    await send_json(
        ws,
        {
            "type": "state",
            "ports": get_available_ports(),
            "patterns": list_patterns(),
        },
    )


async def handle_client(websocket, *_args) -> None:
    loop = asyncio.get_running_loop()
    await send_state(websocket)

    def push_progress(wave: str, percent: int, message: str) -> None:
        asyncio.run_coroutine_threadsafe(
            send_json(
                websocket,
                {
                    "type": "progress",
                    "wave": wave,
                    "percent": percent,
                    "message": message,
                },
            ),
            loop,
        )

    async for raw_msg in websocket:
        try:
            req = json.loads(raw_msg)
        except json.JSONDecodeError:
            await send_json(websocket, {"type": "error", "message": "JSON invalido"})
            continue

        cmd = req.get("cmd")

        if cmd in ("list_ports", "list_state"):
            await send_state(websocket)
            continue

        if cmd == "delete_pattern":
            pattern_id = str(req.get("pattern_id", ""))
            if pattern_id == "__legacy__":
                await send_json(
                    websocket,
                    {"type": "error", "message": "El patron base patron_es8311.json no se elimina desde la UI."},
                )
                continue
            try:
                path = resolve_pattern_path(pattern_id)
                if path.exists():
                    path.unlink()
                await send_json(
                    websocket,
                    {
                        "type": "pattern_deleted",
                        "deleted_id": pattern_id,
                        "patterns": list_patterns(),
                        "message": f"Patrón '{pattern_id}' eliminado.",
                    },
                )
            except Exception as exc:
                await send_json(websocket, {"type": "error", "message": str(exc)})
            continue

        if cmd in ("validate", "calibrate", "test_speaker", "test_mic"):
            port = req.get("port")
            if not port:
                await send_json(
                    websocket, {"type": "error", "message": "Selecciona un puerto COM."}
                )
                continue

            if serial_lock.locked():
                await send_json(
                    websocket,
                    {"type": "error", "message": "Ya hay una prueba en ejecucion."},
                )
                continue

            baud = int(req.get("baud", DEFAULT_BAUD))

            async with serial_lock:
                try:
                    if cmd == "validate":
                        pattern_id = str(req.get("pattern_id", "")).strip()
                        if not pattern_id:
                            raise ValueError("Selecciona una muestra patron para comparar.")
                        target_id = str(req.get("target_id") or req.get("dut_id") or "").strip()
                        save_report = bool(req.get("save_report", True))
                        result = await asyncio.to_thread(
                            run_validation_sync,
                            port,
                            baud,
                            pattern_id,
                            target_id,
                            save_report,
                            push_progress,
                        )
                    elif cmd == "calibrate":
                        pattern_name = str(req.get("pattern_name", "")).strip()
                        notes = str(req.get("notes", "")).strip()
                        runs = max(1, min(10, int(req.get("runs", 5))))
                        result = await asyncio.to_thread(
                            run_calibration_sync,
                            port,
                            baud,
                            pattern_name,
                            runs,
                            notes,
                            push_progress,
                        )
                    elif cmd == "test_speaker":
                        result = await asyncio.to_thread(
                            run_speaker_test_sync, port, baud, push_progress
                        )
                    else:  # test_mic
                        result = await asyncio.to_thread(
                            run_mic_test_sync, port, baud, push_progress
                        )
                    await send_json(websocket, result)
                except Exception as exc:
                                    await send_json(websocket, {"type": "error", "message": str(exc)})
        else:
            await send_json(
                websocket, {"type": "error", "message": f"Comando no soportado: {cmd}"}
            )


async def main() -> None:
    PATTERNS_DIR.mkdir(parents=True, exist_ok=True)
    print(f"Servidor WebSocket ES8311 escuchando en ws://{HOST}:{PORT_WS}")
    async with websockets.serve(handle_client, HOST, PORT_WS, max_size=4 * 1024 * 1024):
        await asyncio.Future()


if __name__ == "__main__":
    asyncio.run(main())