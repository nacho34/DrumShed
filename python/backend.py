#!/usr/bin/env python3
"""One-shot JSON bridge from the JUCE editor to the existing Python builder."""
from __future__ import annotations

import json
import sys
import argparse
import traceback
import uuid
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import soundfile as sf

import drum_sampler_builder_ui as builder


def emit(payload):
    print(json.dumps(payload, default=lambda value: str(value) if isinstance(value, Path) else value), flush=True)


def log(message):
    text = str(message)
    for source, replacement in {
        "·": " | ", "→": "->", "–": "-", "—": "-", "…": "...", "×": "x", "’": "'",
    }.items():
        text = text.replace(source, replacement)
    emit({"type": "log", "message": text})


def serializable_cluster(cluster):
    return {
        "uid": cluster["uid"],
        "name": cluster["name"],
        "piece": cluster["piece"],
        "source_cluster_id": cluster["source_cluster_id"],
        "source_run_dir": cluster.get("source_run_dir", ""),
        "cluster_size": int(cluster["cluster_size"]),
        "bank": [
            {
                "member_index": int(hit["member_index"]),
                "source_hit_index": int(hit["source_hit_index"]),
                "audio_paths": hit["audio_paths"],
            }
            for hit in cluster["bank"]
        ],
    }


def materialize_loaded_preset(clusters):
    destination = builder.OUTPUT_ROOT / "plugin_loaded_presets" / uuid.uuid4().hex
    destination.mkdir(parents=True, exist_ok=True)
    output = []
    for cluster_index, cluster in enumerate(clusters, start=1):
        bank = []
        for hit_index, hit in enumerate(cluster["bank"], start=1):
            audio_paths = {}
            for expression in ("original", "soft", "loud"):
                path = destination / f"cluster_{cluster_index:03d}_hit_{hit_index:03d}_{expression}.wav"
                sf.write(path, hit[expression], builder.SAMPLE_RATE, subtype="PCM_16")
                audio_paths[expression] = str(path)
            bank.append({
                "member_index": hit["member_index"],
                "source_hit_index": hit["source_hit_index"],
                "audio_paths": audio_paths,
            })
        output.append({
            "uid": cluster["uid"],
            "name": cluster["name"],
            "piece": cluster["piece"],
            "source_cluster_id": cluster["source_cluster_id"],
            "source_run_dir": cluster.get("source_run_dir", ""),
            "cluster_size": cluster["cluster_size"],
            "pad_settings": cluster.get("pad_settings", {}),
            "bank": bank,
        })
    return output


def run(request):
    operation = request.get("operation")
    if operation == "generate":
        result = builder.generate_pending_kit(
            str(request["style_words"]),
            [str(piece) for piece in request["kit_pieces"]],
            int(request["bars"]),
            int(request["bpm"]),
            int(request["seed"]),
            int(request["steps"]),
            log,
            log,
        )
        emit({"type": "result", "operation": operation, "payload": result})
        return

    if operation == "lock":
        clusters, manifest = builder.lock_selected_clusters(
            request["clusters"],
            str(request["style_words"]),
            int(request["seed"]),
            int(request["steps"]),
            log,
            log,
        )
        emit({
            "type": "result",
            "operation": operation,
            "payload": {"clusters": [serializable_cluster(cluster) for cluster in clusters],
                        "manifest": str(manifest)},
        })
        return

    if operation == "preset_save":
        clusters = []
        for cluster in request["clusters"]:
            bank = []
            for hit in cluster["bank"]:
                versions = {}
                for expression in ("original", "soft", "loud"):
                    versions[expression], sr = sf.read(
                        hit["audio_paths"][expression], dtype="float32", always_2d=True
                    )
                    if sr != builder.SAMPLE_RATE:
                        raise ValueError(f"Preset source is {sr} Hz; expected {builder.SAMPLE_RATE} Hz.")
                bank.append({**versions,
                             "member_index": int(hit["member_index"]),
                             "source_hit_index": int(hit["source_hit_index"])})
            clusters.append({**cluster, "bank": bank})
        path = Path(request["path"])
        builder.save_sampler_preset(path, clusters)
        emit({"type": "result", "operation": operation, "payload": {"path": str(path)}})
        return

    if operation == "preset_load":
        clusters = builder.load_sampler_preset(Path(request["path"]))
        emit({"type": "result", "operation": operation,
              "payload": {"path": str(request["path"]),
                          "clusters": materialize_loaded_preset(clusters)}})
        return

    raise ValueError(f"Unknown plugin operation: {operation!r}")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--request", required=True)
    args = parser.parse_args()
    try:
        run(json.loads(Path(args.request).read_text(encoding="utf-8")))
    except BaseException:
        emit({"type": "error", "message": traceback.format_exc()})
        raise SystemExit(1)


if __name__ == "__main__":
    main()
