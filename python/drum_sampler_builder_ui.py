#!/usr/bin/env python3
"""Local UI prototype for building and playing an expression-aware drum kit.

Launch from any Python that has numpy, soundfile, librosa, scikit-learn,
open_clip_torch, sounddevice, mido, python-rtmidi, and tkinter installed:

    python python/drum_sampler_builder_ui.py

Stable Audio inference runs in the downloaded MLX environment. Its Gradio
runner is imported in a persistent worker process, so model weights are reused
across the initial loops and soft/loud expression generations.
"""
from __future__ import annotations

import csv
import gc
import json
import math
import os
import queue
import random
import re
import select
import subprocess
import sys
import tempfile
import threading
import time
import uuid
import wave
import zipfile
from datetime import datetime
from pathlib import Path
from tkinter import Tk, StringVar, END, NORMAL, DISABLED, messagebox, filedialog, simpledialog
from tkinter import ttk

import numpy as np
import soundfile as sf
import sounddevice as sd


# Match drum_loop_generation_clustering.ipynb defaults.
DEFAULT_PIECES = ["conga"]
DEFAULT_BARS = 32
DEFAULT_BPM = 120
DEFAULT_STYLE_WORDS = "latin"
DEFAULT_SEED = 1235
DEFAULT_STEPS = 8
MIN_COSINE_SIMILARITY = 0.99
MIN_CLUSTER_HITS = 2
TOP_CLUSTERS_PER_PIECE = 4
MAX_HITS_PER_CLUSTER_FOR_EXPRESSIONS = 5
EXPRESSION_NOISE = 0.30
EXPRESSION_MIN_SECONDS = 1.0
EMBEDDING_MODEL_NAME = "naflexclap_xs"
EMBEDDING_PRETRAINED = "laion_audio_xl_s1b"
SAMPLE_RATE = 44100
SAMPLES_PER_LATENT = 4096
MIDI_BASE_NOTE = 36
# Pin the platform backend so device discovery and live MIDI input use the
# same API. Native MIDI calls are isolated in child processes because some
# python-rtmidi builds abort the whole process on CoreMIDI initialization errors.
MIDI_API = "MACOSX_CORE" if sys.platform == "darwin" else None

MIDI_LIST_WORKER_CODE = r'''import json, sys, traceback
import mido
api = sys.argv[1] or None
kwargs = {"api": api} if api else {}
try:
    print(json.dumps({"ok": True, "names": mido.get_input_names(**kwargs)}), flush=True)
except BaseException:
    print(json.dumps({"ok": False, "error": traceback.format_exc()}), flush=True)
    raise SystemExit(1)
'''

MIDI_INPUT_WORKER_CODE = r'''import json, sys, threading, traceback
import mido
name = sys.argv[1]
api = sys.argv[2] or None
kwargs = {"api": api} if api else {}
write_lock = threading.Lock()
def send(obj):
    with write_lock:
        print(json.dumps(obj), flush=True)
def on_message(message):
    if message.type == "note_on" and int(message.velocity) > 0:
        send({"type": "note_on", "note": int(message.note), "velocity": int(message.velocity)})
    elif message.type == "note_off" or (message.type == "note_on" and int(message.velocity) == 0):
        send({"type": "note_off", "note": int(message.note), "velocity": 0})
try:
    midi_input = mido.open_input(name, callback=on_message, **kwargs)
except BaseException:
    send({"type": "startup_error", "error": traceback.format_exc()})
    raise SystemExit(1)
send({"type": "ready"})
for line in sys.stdin:
    if line.strip() == "quit":
        break
midi_input.close()
'''


def list_midi_inputs() -> list[str]:
    """Enumerate MIDI inputs in a child process to contain native RtMidi aborts."""
    api_name = MIDI_API or ""
    try:
        result = subprocess.run(
            [sys.executable, "-u", "-c", MIDI_LIST_WORKER_CODE, api_name],
            capture_output=True,
            text=True,
            timeout=10.0,
        )
    except subprocess.TimeoutExpired as exc:
        raise RuntimeError("MIDI device scan timed out.") from exc
    lines = [line for line in result.stdout.splitlines() if line.strip()]
    if not lines:
        detail = result.stderr.strip() or f"MIDI worker exited with code {result.returncode}."
        raise RuntimeError(detail)
    try:
        response = json.loads(lines[-1])
    except json.JSONDecodeError as exc:
        raise RuntimeError(result.stderr.strip() or "MIDI worker returned invalid data.") from exc
    if not response.get("ok"):
        raise RuntimeError(response.get("error") or result.stderr.strip() or "MIDI scan failed.")
    return [str(name) for name in response.get("names", [])]


class MidiInputWorker:
    """Run the crash-prone native MIDI backend out of process."""
    def __init__(self, device_name: str, callback):
        self.callback = callback
        self.process = subprocess.Popen(
            [sys.executable, "-u", "-c", MIDI_INPUT_WORKER_CODE,
             device_name, MIDI_API or ""],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            bufsize=1,
        )
        self.stderr_tail: list[str] = []
        self.stderr_thread = threading.Thread(target=self._drain_stderr, daemon=True)
        self.stderr_thread.start()
        ready, _, _ = select.select([self.process.stdout], [], [], 10.0)
        if not ready:
            self.close()
            raise TimeoutError("Timed out while opening the MIDI input.")
        line = self.process.stdout.readline() if self.process.stdout else ""
        if not line:
            detail = "".join(self.stderr_tail[-30:]).strip()
            code = self.process.poll()
            self.close()
            raise RuntimeError(detail or f"MIDI input worker exited with code {code}.")
        try:
            response = json.loads(line)
        except json.JSONDecodeError as exc:
            self.close()
            raise RuntimeError(f"Invalid MIDI worker response: {line[:300]!r}") from exc
        if response.get("type") != "ready":
            detail = response.get("error") or "MIDI worker did not become ready."
            self.close()
            raise RuntimeError(detail)
        self.reader_thread = threading.Thread(target=self._read_messages, daemon=True)
        self.reader_thread.start()

    def _drain_stderr(self):
        if self.process.stderr is None:
            return
        for line in self.process.stderr:
            self.stderr_tail.append(line)
            if len(self.stderr_tail) > 100:
                del self.stderr_tail[:20]

    def _read_messages(self):
        if self.process.stdout is None:
            return
        for line in self.process.stdout:
            try:
                message = json.loads(line)
            except json.JSONDecodeError:
                continue
            if message.get("type") in ("note_on", "note_off"):
                self.callback(message)

    def close(self):
        if self.process.poll() is not None:
            return
        try:
            if self.process.stdin:
                self.process.stdin.write("quit\n")
                self.process.stdin.flush()
                self.process.stdin.close()
            self.process.wait(timeout=3.0)
        except Exception:
            self.process.terminate()
            try:
                self.process.wait(timeout=2.0)
            except subprocess.TimeoutExpired:
                self.process.kill()


def locate_project() -> tuple[Path, Path]:
    here = Path(__file__).resolve().parent
    roots = [here, *here.parents]
    for root in roots:
        for candidate in (
            root / "third_party" / "stable-audio-3",
            root / "stable-audio-3",
            root / "stableaudio3" / "stable-audio-3",
        ):
            if (candidate / "optimized/mlx/scripts/sa3_mlx.py").is_file():
                return root, candidate
    raise FileNotFoundError(
        "Could not locate third_party/stable-audio-3. Run git submodule update --init --recursive."
    )


DRUMSHED_ROOT, SA3_PROJECT = locate_project()
MLX_DIR = SA3_PROJECT / "optimized" / "mlx"
MODEL_PYTHON = Path(os.environ.get(
    "DRUMSHED_MLX_PYTHON", str(MLX_DIR / ".venv" / "bin" / "python")
)).expanduser()
DEFAULT_APP_SUPPORT = (Path.home() / "Library" / "Application Support"
                       / "Wesley Studios" / "Drum Shed")
OUTPUT_ROOT = Path(os.environ.get(
    "DRUMSHED_OUTPUT_DIR", str(DEFAULT_APP_SUPPORT / "Output")
)).expanduser()


# A persistent worker imports the same run_generation() used by sa3_gradio.py.
# Its JSON-line stdout is kept separate from model logs, which go to stderr.
MODEL_WORKER_CODE = r'''import contextlib, json, os, sys, traceback, wave
from pathlib import Path
import numpy as np
mlx_dir = Path(sys.argv[1]).resolve()
sys.path.insert(0, str(mlx_dir / "scripts"))
sys.path.insert(0, str(mlx_dir))
os.chdir(mlx_dir)
with contextlib.redirect_stdout(sys.stderr):
    import sa3_gradio as sa3
print(json.dumps({"ready": True}), flush=True)
for line in sys.stdin:
    try:
        request = json.loads(line)
    except Exception as exc:
        print(json.dumps({"ok": False, "error": f"Bad worker request: {exc}"}), flush=True)
        continue
    if request.get("command") == "quit":
        break
    try:
        with contextlib.redirect_stdout(sys.stderr), contextlib.redirect_stderr(sys.stderr):
            audio, timings = sa3.mlx_call(
                sa3.run_generation,
                "sm-music", "same-s", request["prompt"], "",
                float(request["seconds"]), int(request["steps"]), int(request["seed"]),
                1.0, 1.0, float(request["noise"]), request.get("init_audio"),
                None, None, None,
            )
        if not np.isfinite(audio).all():
            raise RuntimeError("Stable Audio returned NaN/Inf samples")
        output_path = Path(request["output_path"])
        output_path.parent.mkdir(parents=True, exist_ok=True)
        pcm = (np.clip(audio, -1.0, 1.0) * 32767.0).astype(np.int16).T
        with wave.open(str(output_path), "wb") as wav:
            wav.setnchannels(2)
            wav.setsampwidth(2)
            wav.setframerate(sa3.SAMPLE_RATE)
            wav.writeframes(pcm.tobytes())
        print(json.dumps({"ok": True, "output_path": str(output_path), "timings": timings}), flush=True)
    except Exception:
        print(json.dumps({"ok": False, "error": traceback.format_exc()}), flush=True)
'''


class ModelWorker:
    def __init__(self, log):
        if not MODEL_PYTHON.is_file():
            raise FileNotFoundError(f"MLX model Python is missing: {MODEL_PYTHON}")
        self.log = log
        self.process = subprocess.Popen(
            [str(MODEL_PYTHON), "-u", "-c", MODEL_WORKER_CODE, str(MLX_DIR)],
            cwd=MLX_DIR,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            bufsize=1,
        )
        self.stderr_tail: list[str] = []
        self.generation_timings: list[tuple[float, float]] = []
        self.stderr_thread = threading.Thread(target=self._drain_stderr, daemon=True)
        self.stderr_thread.start()
        try:
            ready = self._read_response(timeout=120.0)
        except Exception:
            self.close()
            raise
        if not ready or not ready.get("ready"):
            detail = "".join(self.stderr_tail[-30:])
            self.close()
            raise RuntimeError(f"Stable Audio worker failed to start. {detail}")

    def _drain_stderr(self):
        if self.process.stderr is None:
            return
        for line in self.process.stderr:
            self.stderr_tail.append(line)
            if len(self.stderr_tail) > 100:
                del self.stderr_tail[:20]

    def _read_response(self, timeout: float = 3600.0):
        if self.process.stdout is None:
            raise RuntimeError("Stable Audio worker stdout is unavailable.")
        ready, _, _ = select.select([self.process.stdout], [], [], timeout)
        if not ready:
            raise TimeoutError("Timed out waiting for Stable Audio worker response.")
        line = self.process.stdout.readline()
        if not line:
            detail = "".join(self.stderr_tail[-30:])
            raise RuntimeError(f"Stable Audio worker exited unexpectedly. {detail}")
        try:
            return json.loads(line)
        except json.JSONDecodeError as exc:
            raise RuntimeError(f"Invalid response from Stable Audio worker: {line[:300]!r}") from exc

    def generate(self, prompt: str, output_path: Path, seconds: float, steps: int,
                 seed: int, noise: float, init_audio: Path | None = None) -> Path:
        request = {
            "prompt": prompt,
            "output_path": str(output_path),
            "seconds": float(seconds),
            "steps": int(steps),
            "seed": int(seed),
            "noise": float(noise),
            "init_audio": str(init_audio) if init_audio is not None else None,
        }
        if self.process.poll() is not None or self.process.stdin is None:
            raise RuntimeError("Stable Audio worker is no longer running.")
        started = time.monotonic()
        self.process.stdin.write(json.dumps(request) + "\n")
        self.process.stdin.flush()
        result = self._read_response()
        if not result.get("ok"):
            raise RuntimeError(result.get("error", "Unknown Stable Audio worker error"))
        self.generation_timings.append((float(seconds), time.monotonic() - started))
        return Path(result["output_path"])

    def close(self):
        if self.process.poll() is not None:
            return
        try:
            if self.process.stdin:
                self.process.stdin.write('{"command":"quit"}\n')
                self.process.stdin.flush()
                self.process.stdin.close()
            self.process.wait(timeout=5)
        except Exception:
            self.process.terminate()
            try:
                self.process.wait(timeout=3)
            except subprocess.TimeoutExpired:
                self.process.kill()


class ModelProgress:
    """Show generation calls, elapsed time, and a rough remaining-time estimate."""
    def __init__(self, worker: ModelWorker, emit, planned_seconds: list[float], stage: str):
        self.worker = worker
        self.emit = emit
        self.planned_seconds = list(planned_seconds)
        self.stage = stage
        self.started = time.monotonic()

    def report(self, message: str):
        elapsed = time.monotonic() - self.started
        completed = len(self.worker.generation_timings)
        total = len(self.planned_seconds)
        if not total:
            self.emit(f"{message} · elapsed {format_clock(elapsed)}")
            return
        percent = int(round(100 * completed / total))
        rates = [call_elapsed / max(audio_seconds, 0.1)
                 for audio_seconds, call_elapsed in self.worker.generation_timings[-5:]]
        remaining_audio_seconds = sum(self.planned_seconds[completed:])
        if remaining_audio_seconds <= 0:
            eta = "model calls complete"
        elif rates:
            eta = f"model ETA ~{format_clock(float(np.median(rates)) * remaining_audio_seconds)}"
        else:
            eta = "model ETA estimating after first call"
        self.emit(
            f"{message}  |  {self.stage} {completed}/{total} calls · {percent}% "
            f"· elapsed {format_clock(elapsed)} · {eta}"
        )


class AudioEmbedder:
    """CLAP2 wrapper matching the generation/clustering notebook preprocessing."""
    def __init__(self, log):
        import torch
        import open_clip
        from torch.nn.utils.rnn import pad_sequence

        self.torch = torch
        self.pad_sequence = pad_sequence
        self.device = "mps" if torch.backends.mps.is_available() else "cpu"
        log(f"Loading {EMBEDDING_MODEL_NAME} ({EMBEDDING_PRETRAINED}) on {self.device}.")
        self.model, _, preprocess_factory = open_clip.create_model_and_transforms(
            EMBEDDING_MODEL_NAME,
            pretrained=EMBEDDING_PRETRAINED,
        )
        self.model = self.model.to(self.device).eval()
        self.preprocess = preprocess_factory()
        self.min_samples = int(0.4 * SAMPLE_RATE)
        self.max_samples = int(2.0 * SAMPLE_RATE)

    def _preprocess_audio(self, audio: np.ndarray):
        clip = np.asarray(audio, dtype=np.float32)
        if clip.ndim == 1:
            clip = clip[:, None]
        if clip.shape[1] == 1:
            clip = np.repeat(clip, 2, axis=1)
        elif clip.shape[1] > 2:
            clip = clip[:, :2]
        clip = clip[:self.max_samples]
        if len(clip) < self.min_samples:
            clip = np.pad(clip, ((0, self.min_samples - len(clip)), (0, 0)))
        tensor = self.torch.from_numpy(np.ascontiguousarray(clip.T))
        return self.preprocess((tensor, SAMPLE_RATE))

    def embed_arrays(self, audio_items: list[np.ndarray], batch_size: int = 16) -> np.ndarray:
        if not audio_items:
            return np.empty((0, 0), dtype=np.float32)
        patches = [self._preprocess_audio(audio) for audio in audio_items]
        results = []
        for start in range(0, len(patches), batch_size):
            group = patches[start:start + batch_size]
            batch = {
                key: self.pad_sequence([item[key] for item in group], batch_first=True).to(self.device)
                for key in group[0]
            }
            with self.torch.inference_mode():
                features = self.model.encode_audio(batch, normalize=True)
            results.append(features.detach().cpu().numpy().astype(np.float32))
        return np.concatenate(results, axis=0)

def slug(value: str) -> str:
    text = re.sub(r"[^a-zA-Z0-9_-]+", "_", value.strip()).strip("_")
    return text or "piece"


def local_peak(audio_mono: np.ndarray, sample_index: int, sr: int) -> float:
    window = max(1, int(0.035 * sr))
    end = min(len(audio_mono), int(sample_index) + window)
    if end <= sample_index:
        return 0.0
    return float(np.max(np.abs(audio_mono[int(sample_index):end])))


def detect_hits(loop_audio: np.ndarray, sr: int, log) -> tuple[list[np.ndarray], list[dict]]:
    import librosa

    mono = loop_audio.mean(axis=1)
    if not len(mono) or float(np.max(np.abs(mono))) < 1e-5:
        return [], []
    hop = 512
    onset_env = librosa.onset.onset_strength(y=mono, sr=sr, hop_length=hop)
    detected = librosa.onset.onset_detect(
        onset_envelope=onset_env,
        sr=sr,
        hop_length=hop,
        backtrack=True,
        units="samples",
        wait=2,
    )
    detected = np.unique(np.clip(detected.astype(int), 0, len(mono) - 1))
    peak = float(np.max(np.abs(mono)))
    amplitude_floor = max(peak * 0.01, 1e-5)
    min_gap = int(0.06 * sr)
    ranked = sorted(detected.tolist(), key=lambda index: local_peak(mono, index, sr), reverse=True)
    unique = []
    for onset in ranked:
        if local_peak(mono, onset, sr) < amplitude_floor:
            continue
        if all(abs(onset - chosen) >= min_gap for chosen in unique):
            unique.append(onset)
    onsets = sorted(unique)
    boundaries = onsets + [len(loop_audio)]
    hits, infos = [], []
    for start, end in zip(onsets, boundaries[1:]):
        if end - start < int(0.04 * sr):
            continue
        hit = loop_audio[start:end].copy()
        hit_peak = float(np.max(np.abs(hit)))
        if hit_peak < 1e-6:
            continue
        hit *= min(0.98 / hit_peak, 8.0)
        fade = min(int(0.008 * sr), len(hit) // 2)
        if fade:
            hit[-fade:] *= np.linspace(1.0, 0.0, fade, dtype=np.float32)[:, None]
        hits.append(hit.astype(np.float32, copy=False))
        infos.append({"start_seconds": start / sr, "end_seconds": end / sr,
                      "duration_seconds": len(hit) / sr, "peak": local_peak(mono, start, sr)})
    return hits, infos


def choose_expression_hits(hit_indices: list[int], limit: int = MAX_HITS_PER_CLUSTER_FOR_EXPRESSIONS) -> list[int]:
    """Select a deterministic, evenly spaced subset across the cluster timeline."""
    if len(hit_indices) <= limit:
        return list(hit_indices)
    positions = np.rint(np.linspace(0, len(hit_indices) - 1, num=limit)).astype(int)
    return [hit_indices[int(position)] for position in positions]


def save_cluster_exports(run_dir: Path, piece_hits: dict[str, list[np.ndarray]],
                         piece_clusters: dict[str, list[dict]], log):
    export_root = run_dir / "cluster_hits_temp"
    export_root.mkdir(parents=True, exist_ok=True)
    rows = []
    playable_ids = set()
    for piece, clusters in piece_clusters.items():
        for cluster in clusters:
            if cluster["hit_count"] >= MIN_CLUSTER_HITS and cluster["rank"] <= TOP_CLUSTERS_PER_PIECE:
                playable_ids.add(cluster["cluster_id"])
    for piece, clusters in piece_clusters.items():
        for cluster in clusters:
            cluster_id = cluster["cluster_id"]
            expression_indices = set(cluster.get("expression_hit_indices", []))
            folder = export_root / slug(piece) / f"{slug(cluster_id)}_{cluster['hit_count']:03d}_hits"
            folder.mkdir(parents=True, exist_ok=True)
            for member, hit_index in enumerate(cluster["hit_indices"], start=1):
                path = folder / f"hit_{member:03d}.wav"
                # Keep exported source hits in PCM16 so the included MLX
                # runner can read them directly for audio-to-audio expression
                # generation without requiring ffmpeg for PCM24 WAVs.
                sf.write(path, piece_hits[piece][hit_index], SAMPLE_RATE, subtype="PCM_16")
                rows.append({
                    "piece": piece,
                    "cluster_id": cluster_id,
                    "cluster_rank": cluster["rank"],
                    "cluster_size": cluster["hit_count"],
                    "member_index": member,
                    "source_hit_index": hit_index + 1,
                    "playable": cluster_id in playable_ids,
                    "expression_selected": hit_index in expression_indices,
                    "file": str(path.relative_to(run_dir)),
                })
    path = run_dir / "cluster_manifest.csv"
    fields = ["piece", "cluster_id", "cluster_rank", "cluster_size", "member_index",
              "source_hit_index", "playable", "expression_selected", "file"]
    with path.open("w", newline="", encoding="utf-8") as f:
        writer = csv.DictWriter(f, fieldnames=fields)
        writer.writeheader()
        writer.writerows(rows)
    log(f"Exported {len(rows)} hit files; cluster manifest: {path}")
    return rows


def pad_or_trim(audio: np.ndarray, length: int) -> np.ndarray:
    data = np.asarray(audio, dtype=np.float32)
    if data.ndim == 1:
        data = data[:, None]
    if data.shape[1] == 1:
        data = np.repeat(data, 2, axis=1)
    else:
        data = data[:, :2]
    if len(data) >= length:
        return np.ascontiguousarray(data[:length])
    return np.ascontiguousarray(np.pad(data, ((0, length - len(data)), (0, 0))))


def format_clock(seconds: float) -> str:
    total = max(0, int(round(seconds)))
    hours, remainder = divmod(total, 3600)
    minutes, seconds = divmod(remainder, 60)
    if hours:
        return f"{hours:d}:{minutes:02d}:{seconds:02d}"
    return f"{minutes:02d}:{seconds:02d}"


def generate_cluster_expressions(worker: ModelWorker, cluster: dict,
                                 hit_rows: list[dict], style_words: str,
                                 run_dir: Path, seed_start: int, steps: int,
                                 progress, generation_counter: list[int]):
    """Generate exactly one soft and one loud version for each selected hit."""
    cluster_id = cluster["cluster_id"]
    piece = cluster["piece"]
    expression_root = run_dir / "expression_samples" / slug(cluster_id)
    expression_root.mkdir(parents=True, exist_ok=True)
    result = {
        int(row["member_index"]): {
            "original_path": run_dir / row["file"],
            "source_hit_index": int(row["source_hit_index"]),
        }
        for row in hit_rows
    }

    for expression in ("soft", "loud"):
        prompt = f"{expression} {piece}. {style_words}"
        expression_output = expression_root / expression
        expression_output.mkdir(parents=True, exist_ok=True)
        for selected_hit_number, row in enumerate(hit_rows, start=1):
            member = int(row["member_index"])
            original_path = result[member]["original_path"]
            generation_seconds = max(EXPRESSION_MIN_SECONDS, sf.info(original_path).duration)
            generation_counter[0] += 1
            seed = seed_start + generation_counter[0]
            output_path = expression_output / f"hit_{member:03d}.wav"
            progress(
                f"{cluster_id}: generating {expression} for selected hit "
                f"{selected_hit_number}/{len(hit_rows)} "
                f"(cluster member {member}; {generation_seconds:.2f}s)"
            )
            worker.generate(
                prompt=prompt,
                output_path=output_path,
                seconds=generation_seconds,
                steps=steps,
                seed=seed,
                noise=EXPRESSION_NOISE,
                init_audio=original_path,
            )
            result[member][f"{expression}_path"] = output_path
        progress(f"{cluster_id}: generated one {expression} version per selected hit")
    return result


def generate_pending_kit(style_words: str, kit_pieces: list[str], bars: int, bpm: int,
                         base_seed: int, steps: int, log, progress):
    """Generate kit-piece loops and return the available clusters for audition."""
    try:
        from sklearn.cluster import AgglomerativeClustering
    except Exception as exc:
        raise RuntimeError("Install scikit-learn>=1.4 in the UI Python environment.") from exc

    duration_seconds = bars * 4 * 60.0 / bpm
    if duration_seconds > 120.0:
        raise ValueError(f"Initial loops are {duration_seconds:.1f}s; sm-music supports at most 120s.")
    run_stamp = datetime.now().strftime("%Y%m%d_%H%M%S")
    run_dir = OUTPUT_ROOT / f"{run_stamp}_kit"
    run_dir.mkdir(parents=True, exist_ok=True)
    raw_dir = run_dir / "raw_loops"
    raw_dir.mkdir(parents=True, exist_ok=True)

    worker = ModelWorker(log)
    progress = ModelProgress(
        worker, progress, [duration_seconds] * len(kit_pieces), "initial"
    ).report
    try:
        raw_paths = {}
        for piece_index, piece in enumerate(kit_pieces):
            prompt = f"{bars} bars of {piece} at {bpm} BPM. {style_words} drums, sparse halftime. Solo {piece}"
            seed = int(base_seed + piece_index)
            output_path = raw_dir / f"{slug(piece)}_loop_{bpm}bpm_seed{seed}.wav"
            progress(f"Generating {piece} loop ({duration_seconds:.1f}s; seed {seed})")
            worker.generate(prompt, output_path, duration_seconds, steps, seed, 1.0, None)
            raw_paths[piece] = output_path
            log(f"Saved raw {piece} loop: {output_path}")

        piece_hits = {}
        piece_hit_info = {}
        for piece, path in raw_paths.items():
            audio, sr = sf.read(path, dtype="float32", always_2d=True)
            if sr != SAMPLE_RATE:
                raise ValueError(f"{path} is {sr} Hz; expected {SAMPLE_RATE} Hz.")
            hits, infos = detect_hits(audio, sr, log)
            piece_hits[piece] = hits
            piece_hit_info[piece] = infos
            progress(f"Detected {len(hits)} hits in {piece}")
            log(f"{piece}: {len(hits)} hits")

        embedder = AudioEmbedder(log)
        all_clusters: dict[str, list[dict]] = {}
        playable_clusters: list[dict] = []
        for piece in kit_pieces:
            hits = piece_hits[piece]
            if not hits:
                all_clusters[piece] = []
                log(f"{piece}: no hits to cluster")
                continue
            progress(f"Embedding {len(hits)} {piece} hits")
            vectors = embedder.embed_arrays(hits)
            if len(vectors) == 1:
                labels = np.zeros(1, dtype=int)
            else:
                clusterer = AgglomerativeClustering(
                    n_clusters=None,
                    metric="cosine",
                    linkage="complete",
                    distance_threshold=1.0 - MIN_COSINE_SIMILARITY,
                )
                labels = clusterer.fit_predict(vectors)
            clusters = []
            for label in np.unique(labels):
                indices = np.flatnonzero(labels == label).tolist()
                clusters.append({
                    "piece": piece,
                    "label": int(label),
                    "hit_indices": indices,
                    "hit_count": len(indices),
                })
            clusters.sort(key=lambda item: (-item["hit_count"], item["label"]))
            for rank, cluster in enumerate(clusters, start=1):
                cluster["rank"] = rank
                cluster["cluster_id"] = f"{slug(piece)}_cluster_{rank}"
            all_clusters[piece] = clusters
            chosen = [cluster for cluster in clusters
                      if cluster["hit_count"] >= MIN_CLUSTER_HITS][:TOP_CLUSTERS_PER_PIECE]
            for cluster in chosen:
                cluster["expression_hit_indices"] = choose_expression_hits(cluster["hit_indices"])
                cluster["expression_hit_count"] = len(cluster["expression_hit_indices"])
            playable_clusters.extend(chosen)
            log(
                f"{piece}: {len(hits)} hits → {len(clusters)} clusters; "
                "playable cluster hits/selected expression hits "
                f"{[(item['hit_count'], item['expression_hit_count']) for item in chosen]}"
            )

        if not playable_clusters:
            raise RuntimeError("No playable clusters. Try a different generation or clustering threshold.")
        cluster_manifest_rows = save_cluster_exports(run_dir, piece_hits, all_clusters, log)
        pending_clusters = []
        for cluster in playable_clusters:
            hit_rows = [
                row for row in cluster_manifest_rows
                if row["cluster_id"] == cluster["cluster_id"] and row["expression_selected"]
            ]
            pending_clusters.append({
                "cluster_id": cluster["cluster_id"],
                "piece": cluster["piece"],
                "rank": cluster["rank"],
                "hit_count": cluster["hit_count"],
                "expression_hit_count": cluster["expression_hit_count"],
                "hit_rows": hit_rows,
                "run_dir": run_dir,
            })
        # CLAP is no longer needed while the user auditions the pending batch.
        del embedder
        gc.collect()
        worker.close()
        return {"run_dir": run_dir, "clusters": pending_clusters, "style_words": style_words}
    except Exception:
        worker.close()
        raise


def lock_selected_clusters(pending_clusters: list[dict], style_words: str,
                           base_seed: int, steps: int, log, progress) -> tuple[list[dict], Path]:
    if not pending_clusters:
        raise ValueError("Select at least one pending cluster to lock in.")
    planned_seconds = []
    for cluster in pending_clusters:
        run_dir = Path(cluster["run_dir"])
        for _expression in ("soft", "loud"):
            for row in cluster["hit_rows"]:
                planned_seconds.append(
                    max(EXPRESSION_MIN_SECONDS, sf.info(run_dir / row["file"]).duration)
                )

    worker = ModelWorker(log)
    progress = ModelProgress(worker, progress, planned_seconds, "expression").report
    generation_counter = [0]
    locked = []
    sampler_rows = []
    try:
        progress(
            f"Generating expressions for {len(pending_clusters)} selected clusters "
            f"({len(planned_seconds)} model calls; noise {EXPRESSION_NOISE:.2f})"
        )
        for cluster in pending_clusters:
            run_dir = Path(cluster["run_dir"])
            rows = cluster["hit_rows"]
            expression_records = generate_cluster_expressions(
                worker, cluster, rows, style_words, run_dir,
                base_seed + 10000, steps, progress, generation_counter,
            )
            bank = []
            for row in rows:
                member = int(row["member_index"])
                paths = expression_records[member]
                original_audio, original_sr = sf.read(
                    paths["original_path"], dtype="float32", always_2d=True
                )
                soft_audio, soft_sr = sf.read(
                    paths["soft_path"], dtype="float32", always_2d=True
                )
                loud_audio, loud_sr = sf.read(
                    paths["loud_path"], dtype="float32", always_2d=True
                )
                if original_sr != SAMPLE_RATE or soft_sr != SAMPLE_RATE or loud_sr != SAMPLE_RATE:
                    raise ValueError(f"Sample-rate mismatch in {cluster['cluster_id']} hit {member}.")
                target_length = max(int(round(EXPRESSION_MIN_SECONDS * SAMPLE_RATE)), len(original_audio))
                bank.append({
                    "original": pad_or_trim(original_audio, target_length),
                    "soft": pad_or_trim(soft_audio, target_length),
                    "loud": pad_or_trim(loud_audio, target_length),
                    "member_index": member,
                    "source_hit_index": paths["source_hit_index"],
                    "audio_paths": {
                        "original": str(paths["original_path"]),
                        "soft": str(paths["soft_path"]),
                        "loud": str(paths["loud_path"]),
                    },
                })
                sampler_rows.append({
                    "piece": cluster["piece"],
                    "cluster_id": cluster["cluster_id"],
                    "cluster_rank": cluster["rank"],
                    "cluster_size": cluster["hit_count"],
                    "expression_sample_count": cluster["expression_hit_count"],
                    "expression_generation_seconds": target_length / SAMPLE_RATE,
                    "member_index": member,
                    "source_hit_index": paths["source_hit_index"],
                    "original_audio": str(paths["original_path"]),
                    "soft_audio": str(paths["soft_path"]),
                    "loud_audio": str(paths["loud_path"]),
                })
            locked.append({
                "uid": f"{run_dir.name}_{cluster['cluster_id']}_{uuid.uuid4().hex[:8]}",
                "name": cluster["cluster_id"],
                "piece": cluster["piece"],
                "source_cluster_id": cluster["cluster_id"],
                "source_run_dir": str(run_dir),
                "cluster_size": cluster["hit_count"],
                "bank": bank,
            })
            log(f"Locked {cluster['cluster_id']} with {len(bank)} playable hits.")

        manifest_path = Path(pending_clusters[0]["run_dir"]) / "sampler_manifest.csv"
        with manifest_path.open("w", newline="", encoding="utf-8") as f:
            fields = ["piece", "cluster_id", "cluster_rank", "cluster_size", "member_index",
                      "expression_sample_count", "expression_generation_seconds", "source_hit_index",
                      "original_audio", "soft_audio", "loud_audio"]
            writer = csv.DictWriter(f, fieldnames=fields)
            writer.writeheader()
            writer.writerows(sampler_rows)
        log(f"Locked cluster manifest: {manifest_path}")
        return locked, manifest_path
    finally:
        worker.close()


def save_sampler_preset(path: Path, locked_clusters: list[dict]):
    if not locked_clusters:
        raise ValueError("There are no locked clusters to save.")
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="drum_sampler_preset_") as temp_dir:
        root = Path(temp_dir)
        preset = {"format_version": 1, "clusters": []}
        for cluster_index, cluster in enumerate(locked_clusters, start=1):
            cluster_dir = Path("clusters") / f"cluster_{cluster_index:03d}"
            hits = []
            for hit_index, hit in enumerate(cluster["bank"], start=1):
                files = {}
                for expression in ("original", "soft", "loud"):
                    relative = cluster_dir / f"hit_{hit_index:03d}_{expression}.wav"
                    target = root / relative
                    target.parent.mkdir(parents=True, exist_ok=True)
                    sf.write(target, hit[expression], SAMPLE_RATE, subtype="PCM_16")
                    files[expression] = relative.as_posix()
                hits.append({
                    "member_index": int(hit["member_index"]),
                    "source_hit_index": int(hit["source_hit_index"]),
                    "files": files,
                })
            preset["clusters"].append({
                "uid": cluster["uid"],
                "name": cluster["name"],
                "piece": cluster["piece"],
                "source_cluster_id": cluster["source_cluster_id"],
                "source_run_dir": cluster["source_run_dir"],
                "cluster_size": int(cluster["cluster_size"]),
                "pad_settings": cluster.get("pad_settings", {}),
                "hits": hits,
            })
        manifest_path = root / "preset.json"
        manifest_path.write_text(json.dumps(preset, indent=2), encoding="utf-8")
        with zipfile.ZipFile(path, "w", compression=zipfile.ZIP_DEFLATED) as archive:
            for file_path in root.rglob("*"):
                if file_path.is_file():
                    archive.write(file_path, file_path.relative_to(root).as_posix())


def load_sampler_preset(path: Path) -> list[dict]:
    loaded = []
    with zipfile.ZipFile(path, "r") as archive:
        preset = json.loads(archive.read("preset.json").decode("utf-8"))
        if preset.get("format_version") != 1:
            raise ValueError("Unsupported sampler preset format.")
        for cluster in preset.get("clusters", []):
            bank = []
            for hit in cluster.get("hits", []):
                audio_versions = {}
                for expression in ("original", "soft", "loud"):
                    with archive.open(hit["files"][expression], "r") as wav_file:
                        audio, sr = sf.read(wav_file, dtype="float32", always_2d=True)
                    if sr != SAMPLE_RATE:
                        raise ValueError(f"Preset sample is {sr} Hz; expected {SAMPLE_RATE} Hz.")
                    audio_versions[expression] = audio
                bank.append({
                    **audio_versions,
                    "member_index": int(hit["member_index"]),
                    "source_hit_index": int(hit["source_hit_index"]),
                })
            if not bank:
                raise ValueError(f"Preset cluster {cluster.get('name', '?')} has no hits.")
            loaded.append({
                "uid": str(cluster["uid"]),
                "name": str(cluster["name"]),
                "piece": str(cluster["piece"]),
                "source_cluster_id": str(cluster["source_cluster_id"]),
                "source_run_dir": str(cluster.get("source_run_dir", "")),
                "cluster_size": int(cluster.get("cluster_size", len(bank))),
                "pad_settings": cluster.get("pad_settings", {}),
                "bank": bank,
            })
    if not loaded:
        raise ValueError("This preset contains no clusters.")
    if len(loaded) > 128 - MIDI_BASE_NOTE:
        raise ValueError("This preset has too many clusters for MIDI notes starting at 36.")
    return loaded


class DrumSamplerBuilderUI:
    def __init__(self, root: Tk):
        self.root = root
        self.root.title("Drum Shed")
        self.root.geometry("1120x980")
        self.log_queue: queue.Queue = queue.Queue()
        self.device_scan_lock = threading.Lock()
        self.device_scan_thread: threading.Thread | None = None
        self.pending_clusters: dict[str, dict] = {}
        self.pending_run_dir: Path | None = None
        self.pending_style_words: str | None = None
        self.locked_clusters: list[dict] = []
        self.locked_by_uid: dict[str, dict] = {}
        self.pad_to_cluster: dict[int, str] = {}
        self.generation_active = False
        self.midi_worker: MidiInputWorker | None = None
        self.stream = None
        self.note_events = queue.SimpleQueue()
        self.voices = []
        self.voice_lock = threading.Lock()
        self.rng = random.Random()
        self.master_gain_db = -6.0
        self.release_ms = 30
        self.release_samples = 1323
        self.soft_limit_start = 0.85
        self.soft_limit_ceiling = 0.98
        self._build_ui()
        self._refresh_locked_tree()
        self._refresh_devices()
        self.root.after(100, self._drain_log_queue)
        self.root.protocol("WM_DELETE_WINDOW", self.close)

    def _build_ui(self):
        outer = ttk.Frame(self.root, padding=10)
        outer.pack(fill="both", expand=True)
        outer.columnconfigure(0, weight=1)
        outer.rowconfigure(5, weight=1)

        generation = ttk.LabelFrame(outer, text="Generate a batch of kit pieces", padding=10)
        generation.grid(row=0, column=0, sticky="ew")
        generation.columnconfigure(1, weight=1)
        ttk.Label(generation, text="Style words:").grid(row=0, column=0, sticky="w", padx=(0, 8), pady=3)
        self.style_var = StringVar(value=DEFAULT_STYLE_WORDS)
        ttk.Entry(generation, textvariable=self.style_var).grid(row=0, column=1, columnspan=3, sticky="ew", pady=3)

        ttk.Label(generation, text="Kit pieces:").grid(row=1, column=0, sticky="nw", padx=(0, 8), pady=3)
        self.piece_list = __import__("tkinter").Listbox(generation, height=4, exportselection=False)
        self.piece_list.grid(row=1, column=1, sticky="ew", pady=3)
        for piece in DEFAULT_PIECES:
            self.piece_list.insert(END, piece)
        piece_controls = ttk.Frame(generation)
        piece_controls.grid(row=1, column=2, columnspan=2, sticky="nsew", padx=(8, 0))
        self.piece_entry = StringVar()
        ttk.Entry(piece_controls, textvariable=self.piece_entry, width=18).grid(row=0, column=0, sticky="ew", pady=2)
        ttk.Button(piece_controls, text="Add piece", command=self._add_piece).grid(row=0, column=1, padx=5, pady=2)
        ttk.Button(piece_controls, text="Remove selected", command=self._remove_piece).grid(row=1, column=0, columnspan=2, sticky="ew", pady=2)

        fields = ttk.Frame(generation)
        fields.grid(row=2, column=0, columnspan=4, sticky="ew", pady=(8, 3))
        for col in range(8):
            fields.columnconfigure(col, weight=1)
        self.bars_var = StringVar(value=str(DEFAULT_BARS))
        self.bpm_var = StringVar(value=str(DEFAULT_BPM))
        self.seed_var = StringVar(value=str(DEFAULT_SEED))
        self.steps_var = StringVar(value=str(DEFAULT_STEPS))
        for col, label, var in [
            (0, "Bars", self.bars_var), (2, "BPM", self.bpm_var),
            (4, "Seed", self.seed_var), (6, "Steps", self.steps_var),
        ]:
            ttk.Label(fields, text=label).grid(row=0, column=col, sticky="w")
            ttk.Entry(fields, textvariable=var, width=8).grid(row=0, column=col + 1, sticky="ew", padx=(3, 8))
        ttk.Label(fields, text="Stage 1 extracts the top 4 clusters/piece · Stage 2 generates one soft + loud per selected hit · max 5 hits/cluster · noise 0.30 · min 1s/source length").grid(
            row=1, column=0, columnspan=8, sticky="w", pady=(7, 0)
        )

        self.generate_button = ttk.Button(generation, text="Generate Kit", command=self._start_build)
        self.generate_button.grid(row=3, column=0, columnspan=4, sticky="ew", pady=(10, 2))

        pending_frame = ttk.LabelFrame(outer, text="Current batch · audition and choose clusters", padding=8)
        pending_frame.grid(row=1, column=0, sticky="nsew", pady=(8, 0))
        pending_frame.columnconfigure(0, weight=1)
        pending_frame.rowconfigure(0, weight=1)
        self.pending_tree = ttk.Treeview(
            pending_frame,
            columns=("piece", "cluster", "hits", "expression_hits"),
            show="headings",
            selectmode="extended",
            height=5,
        )
        for column, heading, width, anchor in (
            ("piece", "Generated piece", 150, "w"),
            ("cluster", "Available cluster", 260, "w"),
            ("hits", "Cluster hits", 100, "center"),
            ("expression_hits", "Expression samples", 130, "center"),
        ):
            self.pending_tree.heading(column, text=heading)
            self.pending_tree.column(column, width=width, anchor=anchor, stretch=column == "cluster")
        self.pending_tree.grid(row=0, column=0, columnspan=5, sticky="nsew")
        self.pending_tree.bind("<<TreeviewSelect>>", lambda _event: self._update_action_states())
        pending_scroll = ttk.Scrollbar(pending_frame, orient="vertical", command=self.pending_tree.yview)
        pending_scroll.grid(row=0, column=5, sticky="ns")
        self.pending_tree.configure(yscrollcommand=pending_scroll.set)
        self.pending_tree.bind("<Double-1>", self._preview_pending_event)
        pending_actions = ttk.Frame(pending_frame)
        pending_actions.grid(row=1, column=0, columnspan=6, sticky="ew", pady=(6, 0))
        self.preview_button = ttk.Button(pending_actions, text="Preview selected", command=self._preview_selected_pending)
        self.preview_button.pack(side="left")
        self.lock_button = ttk.Button(pending_actions, text="Lock in selection", command=self._lock_in_selection)
        self.lock_button.pack(side="left", padx=6)
        self.discard_button = ttk.Button(pending_actions, text="Discard current batch", command=self._discard_pending)
        self.discard_button.pack(side="left")
        ttk.Label(pending_actions, text="Double-click a row to audition up to 5 representative hits.").pack(side="right")

        locked_frame = ttk.LabelFrame(outer, text="Locked kit · MIDI notes start at 36", padding=8)
        locked_frame.grid(row=2, column=0, sticky="nsew", pady=(8, 0))
        locked_frame.columnconfigure(0, weight=1)
        locked_frame.rowconfigure(0, weight=1)
        self.locked_tree = ttk.Treeview(
            locked_frame,
            columns=("note", "name", "piece", "source", "hits"),
            show="headings",
            selectmode="browse",
            height=6,
        )
        for column, heading, width, anchor in (
            ("note", "MIDI", 65, "center"),
            ("name", "Playable name", 190, "w"),
            ("piece", "Generated piece", 140, "w"),
            ("source", "Source cluster", 240, "w"),
            ("hits", "Hits", 65, "center"),
        ):
            self.locked_tree.heading(column, text=heading)
            self.locked_tree.column(column, width=width, anchor=anchor, stretch=column in ("name", "source"))
        self.locked_tree.grid(row=0, column=0, columnspan=6, sticky="nsew")
        self.locked_tree.bind("<<TreeviewSelect>>", lambda _event: self._update_action_states())
        locked_scroll = ttk.Scrollbar(locked_frame, orient="vertical", command=self.locked_tree.yview)
        locked_scroll.grid(row=0, column=6, sticky="ns")
        self.locked_tree.configure(yscrollcommand=locked_scroll.set)
        self.locked_tree.bind("<Double-1>", lambda _event: self._rename_locked_cluster())
        locked_actions = ttk.Frame(locked_frame)
        locked_actions.grid(row=1, column=0, columnspan=7, sticky="ew", pady=(6, 0))
        self.move_up_button = ttk.Button(locked_actions, text="Move up", command=lambda: self._move_locked(-1))
        self.move_up_button.pack(side="left")
        self.move_down_button = ttk.Button(locked_actions, text="Move down", command=lambda: self._move_locked(1))
        self.move_down_button.pack(side="left", padx=4)
        self.rename_button = ttk.Button(locked_actions, text="Rename", command=self._rename_locked_cluster)
        self.rename_button.pack(side="left", padx=4)
        self.save_preset_button = ttk.Button(locked_actions, text="Save preset…", command=self._save_preset)
        self.save_preset_button.pack(side="right")
        self.load_preset_button = ttk.Button(locked_actions, text="Load preset…", command=self._load_preset)
        self.load_preset_button.pack(side="right", padx=6)

        sampler = ttk.LabelFrame(outer, text="Sampler · locked clusters only", padding=8)
        sampler.grid(row=3, column=0, sticky="ew", pady=(8, 0))
        sampler.columnconfigure(1, weight=1)
        sampler.columnconfigure(3, weight=1)
        ttk.Label(sampler, text="MIDI input:").grid(row=0, column=0, sticky="w", padx=(0, 6), pady=3)
        # Editable so a known MIDI port can still be entered if native device
        # discovery is unavailable on this machine.
        self.midi_combo = ttk.Combobox(sampler, state="normal", values=[])
        self.midi_combo.grid(row=0, column=1, sticky="ew", pady=3)
        ttk.Label(sampler, text="Audio output:").grid(row=0, column=2, sticky="w", padx=(12, 6), pady=3)
        self.audio_combo = ttk.Combobox(sampler, state="readonly", values=[])
        self.audio_combo.grid(row=0, column=3, sticky="ew", pady=3)
        device_buttons = ttk.Frame(sampler)
        device_buttons.grid(row=1, column=0, columnspan=4, sticky="ew", pady=(5, 2))
        ttk.Button(device_buttons, text="Refresh devices", command=self._refresh_devices).pack(side="left")
        self.start_button = ttk.Button(device_buttons, text="Start sampler", command=self._start_sampler, state=DISABLED)
        self.start_button.pack(side="left", padx=6)
        self.stop_button = ttk.Button(device_buttons, text="Stop sampler", command=self._stop_sampler, state=DISABLED)
        self.stop_button.pack(side="left")

        self.status_var = StringVar(value="Ready. Generate clusters, audition them, and lock the ones to keep.")
        ttk.Label(outer, textvariable=self.status_var, wraplength=1080).grid(row=4, column=0, sticky="ew", pady=(8, 2))
        log_frame = ttk.LabelFrame(outer, text="Progress", padding=5)
        log_frame.grid(row=5, column=0, sticky="nsew", pady=(5, 0))
        log_frame.rowconfigure(0, weight=1)
        log_frame.columnconfigure(0, weight=1)
        self.log_text = __import__("tkinter").Text(log_frame, height=18, wrap="word", state=DISABLED)
        self.log_text.grid(row=0, column=0, sticky="nsew")
        scroll = ttk.Scrollbar(log_frame, orient="vertical", command=self.log_text.yview)
        scroll.grid(row=0, column=1, sticky="ns")
        self.log_text.configure(yscrollcommand=scroll.set)

    def log(self, message: str):
        self.log_queue.put(("log", str(message)))

    def progress(self, message: str):
        self.log_queue.put(("status", str(message)))

    def _drain_log_queue(self):
        try:
            while True:
                kind, message = self.log_queue.get_nowait()
                if kind == "devices":
                    self._apply_device_scan(*message)
                elif kind == "pending_ready":
                    self._pending_ready(message)
                elif kind == "locked_ready":
                    self._locked_ready(*message)
                elif kind == "generation_error":
                    self._generation_failed(*message)
                elif kind == "status":
                    self.status_var.set(message)
                else:
                    self.log_text.configure(state=NORMAL)
                    self.log_text.insert(END, message + "\n")
                    self.log_text.see(END)
                    self.log_text.configure(state=DISABLED)
        except queue.Empty:
            pass
        if self.root.winfo_exists():
            self.root.after(100, self._drain_log_queue)

    def _add_piece(self):
        piece = " ".join(self.piece_entry.get().strip().lower().split())
        if not piece:
            return
        existing = [self.piece_list.get(i) for i in range(self.piece_list.size())]
        if piece not in existing:
            self.piece_list.insert(END, piece)
        self.piece_entry.set("")

    def _remove_piece(self):
        selection = self.piece_list.curselection()
        if selection:
            self.piece_list.delete(selection[0])

    def _refresh_devices(self):
        if self.device_scan_lock.locked():
            self.log("Device scan is already running.")
            return
        self.device_scan_lock.acquire()
        self.progress("Scanning MIDI and audio devices…")
        self.device_scan_thread = threading.Thread(
            target=self._scan_devices_in_background,
            daemon=True,
        )
        self.device_scan_thread.start()

    def _scan_devices_in_background(self):
        midi_names = []
        midi_error = None
        try:
            midi_names = list_midi_inputs()
        except Exception as exc:
            midi_error = str(exc)
        output_names = []
        default_device = None
        audio_error = None
        try:
            default = sd.default.device[1]
            default_device = default
            for index, info in enumerate(sd.query_devices()):
                if info["max_output_channels"] > 0:
                    label = f"{index} | {info['name']}"
                    output_names.append(label)
        except Exception as exc:
            audio_error = str(exc)
        self.log_queue.put(("devices", (midi_names, midi_error, output_names, default_device, audio_error)))
        self.device_scan_lock.release()

    def _apply_device_scan(self, midi_names, midi_error, output_names, default_device, audio_error):
        if not self.root.winfo_exists():
            return
        self.midi_combo["values"] = midi_names
        if midi_names and not self.midi_combo.get():
            self.midi_combo.current(0)
        if midi_error:
            self.log(f"MIDI device scan failed in isolated worker: {midi_error}")
            self.log("The MIDI input field remains editable; enter a known port name to retry.")
        self.audio_combo["values"] = output_names
        default_label = next(
            (v for v in output_names if default_device is not None and v.startswith(f"{default_device} |")),
            output_names[0] if output_names else None,
        )
        if default_label and not self.audio_combo.get():
            self.audio_combo.set(default_label)
        if audio_error:
            self.log(f"Audio device scan failed: {audio_error}")
        self.status_var.set("Device scan finished.")

    def _update_action_states(self):
        busy = self.generation_active
        has_pending = bool(self.pending_clusters)
        has_locked = bool(self.locked_clusters)
        pending_selection = bool(self.pending_tree.selection())
        locked_selection = bool(self.locked_tree.selection())
        self.generate_button.configure(state=DISABLED if busy or has_pending else NORMAL)
        self.preview_button.configure(state=NORMAL if has_pending and pending_selection and not busy else DISABLED)
        self.lock_button.configure(state=NORMAL if has_pending and not busy else DISABLED)
        self.discard_button.configure(state=NORMAL if has_pending and not busy else DISABLED)
        self.start_button.configure(
            state=NORMAL if has_locked and not busy and self.stream is None else DISABLED
        )
        self.stop_button.configure(state=NORMAL if self.stream is not None else DISABLED)
        edit_state = NORMAL if has_locked and locked_selection and not busy and self.stream is None else DISABLED
        self.move_up_button.configure(state=edit_state)
        self.move_down_button.configure(state=edit_state)
        self.rename_button.configure(state=edit_state)
        self.save_preset_button.configure(state=NORMAL if has_locked and not busy else DISABLED)
        self.load_preset_button.configure(state=NORMAL if not busy and self.stream is None else DISABLED)

    def _refresh_locked_tree(self, selected_uid: str | None = None):
        for item_id in self.locked_tree.get_children():
            self.locked_tree.delete(item_id)
        self.locked_by_uid = {cluster["uid"]: cluster for cluster in self.locked_clusters}
        self.pad_to_cluster = {}
        for index, cluster in enumerate(self.locked_clusters):
            midi_note = MIDI_BASE_NOTE + index
            self.pad_to_cluster[midi_note] = cluster["uid"]
            self.locked_tree.insert(
                "", "end", iid=cluster["uid"],
                values=(midi_note, cluster["name"], cluster["piece"],
                        cluster["source_cluster_id"], len(cluster["bank"])),
            )
        if selected_uid in self.locked_by_uid:
            self.locked_tree.selection_set(selected_uid)
            self.locked_tree.focus(selected_uid)
        self._update_action_states()

    def _refresh_pending_tree(self):
        for item_id in self.pending_tree.get_children():
            self.pending_tree.delete(item_id)
        for cluster_id, cluster in self.pending_clusters.items():
            self.pending_tree.insert(
                "", "end", iid=cluster_id,
                values=(cluster["piece"], cluster_id, cluster["hit_count"],
                        cluster["expression_hit_count"]),
            )
        self._update_action_states()

    def _start_build(self):
        if self.generation_active:
            return
        if self.pending_clusters:
            messagebox.showinfo("Current batch pending", "Lock or discard the current batch before generating another.")
            return
        pieces = [self.piece_list.get(i).strip() for i in range(self.piece_list.size())]
        style = self.style_var.get().strip()
        try:
            bars = int(self.bars_var.get())
            bpm = int(self.bpm_var.get())
            seed = int(self.seed_var.get())
            steps = int(self.steps_var.get())
        except ValueError:
            messagebox.showerror("Invalid settings", "Bars, BPM, seed, and steps must be integers.")
            return
        if not pieces or not style:
            messagebox.showerror("Missing input", "Enter style words and keep at least one kit piece.")
            return
        if bars < 1 or bpm < 1 or steps < 1:
            messagebox.showerror("Invalid settings", "Bars, BPM, and steps must be positive.")
            return
        if bars * 4 * 60.0 / bpm > 120.0:
            messagebox.showerror("Clip too long", "sm-music supports up to 120 seconds; reduce bars or increase BPM.")
            return
        if self.stream is not None:
            self._stop_sampler()
        self.generation_active = True
        self._update_action_states()
        self.status_var.set("Generating raw loops and extracting clusters…")
        self.log_text.configure(state=NORMAL)
        self.log_text.delete("1.0", END)
        self.log_text.configure(state=DISABLED)
        threading.Thread(
            target=self._generate_pending_in_background,
            args=(style, pieces, bars, bpm, seed, steps),
            daemon=True,
        ).start()

    def _generate_pending_in_background(self, style, pieces, bars, bpm, seed, steps):
        try:
            self.progress("Stage 1: generating kit-piece loops and extracting clusters. No expressions yet.")
            result = generate_pending_kit(style, pieces, bars, bpm, seed, steps, self.log, self.progress)
            self.log_queue.put(("pending_ready", result))
        except Exception as exc:
            self.log_queue.put(("generation_error", ("generate", f"{type(exc).__name__}: {exc}")))

    def _pending_ready(self, result):
        self.pending_run_dir = result["run_dir"]
        self.pending_style_words = result["style_words"]
        self.pending_clusters = {cluster["cluster_id"]: cluster for cluster in result["clusters"]}
        self._refresh_pending_tree()
        self.generation_active = False
        self._update_action_states()
        self.status_var.set(f"Batch ready: preview clusters and lock in the ones to keep · {self.pending_run_dir}")
        self.log(f"Extracted {len(self.pending_clusters)} available clusters in {self.pending_run_dir}.")
        self.log("Select one or more rows, preview them, then lock the selection to generate expressions.")

    def _lock_in_selection(self):
        if self.generation_active:
            return
        selected_ids = self.pending_tree.selection()
        if not selected_ids:
            messagebox.showinfo("No clusters selected", "Select the clusters you want to keep first.")
            return
        selected = [self.pending_clusters[cluster_id] for cluster_id in selected_ids]
        if len(self.locked_clusters) + len(selected) > 128 - MIDI_BASE_NOTE:
            messagebox.showerror(
                "Too many locked clusters",
                f"MIDI notes starting at {MIDI_BASE_NOTE} can map at most {128 - MIDI_BASE_NOTE} clusters.",
            )
            return
        try:
            seed = int(self.seed_var.get())
            steps = int(self.steps_var.get())
        except ValueError:
            messagebox.showerror("Invalid settings", "Seed and steps must be integers.")
            return
        style = (self.pending_style_words or "").strip()
        if not style:
            messagebox.showerror("Missing style", "The pending batch has no saved style words. Regenerate the batch.")
            return
        self.generation_active = True
        self._update_action_states()
        self.status_var.set(f"Generating expressions for {len(selected)} selected clusters…")
        threading.Thread(
            target=self._lock_in_background,
            args=(selected, style, seed, steps),
            daemon=True,
        ).start()

    def _lock_in_background(self, selected, style, seed, steps):
        try:
            locked, manifest = lock_selected_clusters(
                selected, style, seed, steps, self.log, self.progress
            )
            self.log_queue.put(("locked_ready", (locked, manifest)))
        except Exception as exc:
            self.log_queue.put(("generation_error", ("lock", f"{type(exc).__name__}: {exc}")))

    def _locked_ready(self, clusters, manifest_path):
        self.locked_clusters.extend(clusters)
        self.pending_clusters.clear()
        self.pending_run_dir = None
        self.pending_style_words = None
        self.generation_active = False
        self._refresh_pending_tree()
        self._refresh_locked_tree()
        self.status_var.set(f"Locked {len(clusters)} new clusters · cumulative kit has {len(self.locked_clusters)}")
        self.log(f"Locked {len(clusters)} clusters. Expressions saved in {manifest_path.parent}.")
        self.log("Unselected clusters from this batch have been discarded from the playable kit.")

    def _generation_failed(self, stage, detail):
        self.generation_active = False
        self._update_action_states()
        self.status_var.set(f"{stage.capitalize()} failed. See the progress log.")
        self.log(f"{stage.capitalize()} failed: {detail}")
        if stage == "lock":
            self.log("The pending batch is still available; you can retry locking the selected clusters.")

    def _discard_pending(self):
        if self.generation_active:
            return
        self.pending_clusters.clear()
        self.pending_run_dir = None
        self.pending_style_words = None
        self._refresh_pending_tree()
        self.status_var.set("Pending batch discarded. Locked clusters are unchanged.")
        self.log("Discarded the pending batch from the playable kit.")

    def _preview_pending_event(self, _event):
        self._preview_selected_pending()

    def _preview_selected_pending(self):
        selected_ids = self.pending_tree.selection()
        if not selected_ids:
            return
        cluster = self.pending_clusters[selected_ids[0]]
        run_dir = Path(cluster["run_dir"])
        pieces = []
        gap = np.zeros((int(0.12 * SAMPLE_RATE), 2), dtype=np.float32)
        for row in cluster["hit_rows"][:MAX_HITS_PER_CLUSTER_FOR_EXPRESSIONS]:
            audio, sr = sf.read(run_dir / row["file"], dtype="float32", always_2d=True)
            if sr != SAMPLE_RATE:
                raise ValueError(f"Preview sample is {sr} Hz; expected {SAMPLE_RATE} Hz.")
            pieces.append(audio[:int(1.5 * SAMPLE_RATE), :2])
            pieces.append(gap)
        preview = np.concatenate(pieces, axis=0) if pieces else np.zeros((1, 2), dtype=np.float32)
        try:
            device = None
            if self.audio_combo.get():
                device = int(self.audio_combo.get().split("|", 1)[0].strip())
            sd.stop()
            sd.play(preview, samplerate=SAMPLE_RATE, device=device)
            self.status_var.set(f"Previewing {cluster['cluster_id']} · up to {len(cluster['hit_rows'])} representative hits")
        except Exception as exc:
            messagebox.showerror("Preview failed", str(exc))

    def _selected_locked_uid(self):
        selection = self.locked_tree.selection()
        return selection[0] if selection else None

    def _move_locked(self, direction: int):
        uid = self._selected_locked_uid()
        if uid is None or self.generation_active or self.stream is not None:
            return
        index = next((i for i, item in enumerate(self.locked_clusters) if item["uid"] == uid), None)
        if index is None:
            return
        next_index = index + direction
        if not 0 <= next_index < len(self.locked_clusters):
            return
        self.locked_clusters[index], self.locked_clusters[next_index] = (
            self.locked_clusters[next_index], self.locked_clusters[index]
        )
        self._refresh_locked_tree(selected_uid=uid)
        self.log(f"Moved {self.locked_by_uid[uid]['name']} to MIDI {MIDI_BASE_NOTE + next_index}.")

    def _rename_locked_cluster(self):
        uid = self._selected_locked_uid()
        if uid is None or self.generation_active or self.stream is not None:
            return
        cluster = self.locked_by_uid[uid]
        name = simpledialog.askstring(
            "Rename locked cluster", "Playable cluster name:",
            initialvalue=cluster["name"], parent=self.root,
        )
        if name is None:
            return
        name = " ".join(name.strip().split())
        if not name:
            messagebox.showerror("Invalid name", "Cluster name cannot be empty.")
            return
        cluster["name"] = name
        self._refresh_locked_tree(selected_uid=uid)
        self.log(f"Renamed locked cluster to {name}.")

    def _save_preset(self):
        if self.generation_active:
            messagebox.showinfo("Generation in progress", "Wait until generation finishes before saving a preset.")
            return
        if not self.locked_clusters:
            messagebox.showinfo("No locked clusters", "Lock in at least one cluster before saving a preset.")
            return
        path = filedialog.asksaveasfilename(
            parent=self.root,
            title="Save sampler preset",
            defaultextension=".zip",
            filetypes=[("Drum sampler preset", "*.zip")],
            initialfile="drum_kit_preset.zip",
        )
        if not path:
            return
        try:
            save_sampler_preset(Path(path), self.locked_clusters)
            self.log(f"Saved sampler preset: {path}")
            self.status_var.set(f"Preset saved: {path}")
        except Exception as exc:
            messagebox.showerror("Preset save failed", str(exc))

    def _load_preset(self):
        if self.generation_active or self.stream is not None:
            messagebox.showinfo("Busy", "Stop generation and the sampler before loading a preset.")
            return
        path = filedialog.askopenfilename(
            parent=self.root,
            title="Load sampler preset",
            filetypes=[("Drum sampler preset", "*.zip")],
        )
        if not path:
            return
        if self.locked_clusters and not messagebox.askyesno(
            "Replace locked kit?", "Loading a preset replaces the current locked kit. Continue?", parent=self.root
        ):
            return
        try:
            self.locked_clusters = load_sampler_preset(Path(path))
            self._refresh_locked_tree()
            self.status_var.set(f"Loaded preset: {path}")
            self.log(f"Loaded {len(self.locked_clusters)} locked clusters from preset {path}.")
        except Exception as exc:
            messagebox.showerror("Preset load failed", str(exc))

    def _start_sampler(self):
        if self.stream is not None:
            return
        if not self.locked_clusters or not self.pad_to_cluster:
            messagebox.showerror("No locked clusters", "Lock in clusters or load a preset before starting the sampler.")
            return
        midi_name = self.midi_combo.get()
        if not midi_name:
            messagebox.showerror("No MIDI input", "Connect a controller and refresh devices.")
            return
        audio_text = self.audio_combo.get()
        if not audio_text:
            messagebox.showerror("No audio output", "Choose an output device and refresh devices.")
            return
        try:
            audio_id = int(audio_text.split("|", 1)[0].strip())
            audio_info = sd.query_devices(audio_id, kind="output")
            if audio_info["max_output_channels"] < 2:
                raise ValueError(f"{audio_info['name']} has fewer than two output channels")
            self.note_events = queue.SimpleQueue()
            self.voices = []
            self.release_samples = max(1, int(SAMPLE_RATE * self.release_ms / 1000))
            self.midi_worker = MidiInputWorker(midi_name, self._midi_callback)
            self.stream = sd.OutputStream(
                device=audio_id,
                samplerate=SAMPLE_RATE,
                channels=2,
                dtype="float32",
                blocksize=256,
                latency="low",
                callback=self._audio_callback,
            )
            self.stream.start()
        except Exception as exc:
            if self.midi_worker is not None:
                self.midi_worker.close()
                self.midi_worker = None
            if self.stream is not None:
                try:
                    self.stream.stop()
                    self.stream.close()
                except Exception:
                    pass
                self.stream = None
            messagebox.showerror("Sampler failed to start", str(exc))
            return
        self.status_var.set(f"Sampler running: {len(self.pad_to_cluster)} locked clusters mapped")
        midi_backend = f" ({MIDI_API})" if MIDI_API else ""
        self.log(f"Sampler running on MIDI {midi_name}{midi_backend}; audio {audio_info['name']}.")
        for note, uid in self.pad_to_cluster.items():
            self.log(f"MIDI {note} → {self.locked_by_uid[uid]['name']}")
        self._update_action_states()

    def _midi_callback(self, message):
        message_type = message.get("type")
        if message_type == "worker_exit":
            detail = message.get("error") or "The MIDI worker exited unexpectedly."
            self.log(f"MIDI input stopped: {detail}")
            return
        if message_type == "note_on":
            note = int(message["note"])
            velocity = int(message["velocity"])
            cluster_id = self.pad_to_cluster.get(note)
            if cluster_id is None:
                self.log(f"MIDI note {note} velocity {velocity}: UNMAPPED NOTE")
                return
            cluster = self.locked_by_uid.get(cluster_id)
            bank = cluster["bank"] if cluster is not None else []
            if not bank:
                return
            triplet = self.rng.choice(bank)
            amount = velocity / 127.0
            if amount <= 0.5:
                blend = amount * 2.0
                sample = triplet["soft"] * (1.0 - blend) + triplet["original"] * blend
            else:
                blend = (amount - 0.5) * 2.0
                sample = triplet["original"] * (1.0 - blend) + triplet["loud"] * blend
            sample = np.ascontiguousarray(sample, dtype=np.float32)
            gain = (velocity / 127.0) ** 1.4 * (10 ** (self.master_gain_db / 20.0))
            self.note_events.put(("on", note, sample, gain))
            self.log(f"MIDI note {note} → {cluster['name']}; velocity {velocity}; random hit {triplet['source_hit_index']}; mix={amount:.2f}")
        elif message_type == "note_off":
            self.note_events.put(("off", int(message["note"]), None, 0.0))

    def _audio_callback(self, outdata, frames, time_info, status):
        outdata.fill(0)
        while True:
            try:
                event, note, sample, gain = self.note_events.get_nowait()
            except queue.Empty:
                break
            if event == "on":
                self.voices.append([sample, 0, gain, note, None])
            else:
                for voice in self.voices:
                    if voice[3] == note and voice[4] is None:
                        voice[4] = self.release_samples
        alive = []
        for voice in self.voices:
            sample, position, gain, note, release_remaining = voice
            count = min(frames, len(sample) - position)
            if release_remaining is not None:
                count = min(count, release_remaining)
            if count > 0:
                segment = sample[position:position + count, :2]
                if release_remaining is None:
                    outdata[:count, :2] += segment * gain
                else:
                    envelope = np.arange(release_remaining, release_remaining - count, -1, dtype=np.float32)
                    envelope /= max(1, self.release_samples)
                    outdata[:count, :2] += segment * (gain * envelope[:, None])
                    release_remaining -= count
                position += count
            voice[1] = position
            voice[4] = release_remaining
            if position < len(sample) and (release_remaining is None or release_remaining > 0):
                alive.append(voice)
        self.voices[:] = alive
        magnitude = np.abs(outdata)
        over = magnitude > self.soft_limit_start
        if np.any(over):
            compressed = self.soft_limit_start + (self.soft_limit_ceiling - self.soft_limit_start) * np.tanh(
                (magnitude[over] - self.soft_limit_start) / (self.soft_limit_ceiling - self.soft_limit_start)
            )
            outdata[over] = np.sign(outdata[over]) * compressed

    def _stop_sampler(self):
        if self.midi_worker is not None:
            try:
                self.midi_worker.close()
            except Exception:
                pass
            self.midi_worker = None
        if self.stream is not None:
            try:
                self.stream.stop()
                self.stream.close()
            except Exception:
                pass
            self.stream = None
        self.voices.clear()
        self._update_action_states()
        self.status_var.set("Sampler stopped.")
        self.log("Sampler stopped.")

    def close(self):
        self._stop_sampler()
        self.root.destroy()


def main():
    if not MODEL_PYTHON.is_file():
        raise SystemExit(
            f"Model environment not found: {MODEL_PYTHON}\n"
            f"Run the model install script in {MLX_DIR} first."
        )
    root = Tk()
    try:
        DrumSamplerBuilderUI(root)
    except Exception as exc:
        messagebox.showerror("Startup error", f"{type(exc).__name__}: {exc}")
        raise
    root.mainloop()


if __name__ == "__main__":
    main()
