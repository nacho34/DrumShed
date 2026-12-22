#!/usr/bin/env python3
"""Prefetch DrumShed model files into the Hugging Face cache.

No model weights are written into the DrumShed Git worktree. The Stable Audio
runtime may create ignored symlinks under its own `optimized/mlx/models/mlx/`
directory when it first loads a cached file.
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
LOCK_PATH = ROOT / "models.lock.json"


def load_lock() -> dict:
    return json.loads(LOCK_PATH.read_text(encoding="utf-8"))


def hub_api():
    try:
        from huggingface_hub import HfApi, hf_hub_download
    except ImportError as exc:
        raise SystemExit(
            "huggingface_hub is required. Install project dependencies with "
            "./scripts/setup.sh or `python -m pip install huggingface_hub`."
        ) from exc
    return HfApi(), hf_hub_download


def download_stable_audio(lock: dict, bundle: str, api, download) -> None:
    spec = lock["stable_audio_3"]
    if bundle == "all":
        bundle_names = list(spec["bundles"])
    else:
        bundle_names = [bundle]

    filenames = list(spec["shared_files"])
    for name in bundle_names:
        filenames.extend(spec["bundles"][name])

    for filename in dict.fromkeys(filenames):
        print(f"Stable Audio 3: {filename}")
        path = download(
            repo_id=spec["repo_id"],
            filename=filename,
            revision=spec["revision"],
        )
        print(f"  cached at {path}")


def download_clap(lock: dict, api, download) -> None:
    spec = lock["clap2_xs"]
    info = api.model_info(spec["repo_id"], revision=spec["revision"])
    available = {item.rfilename for item in info.siblings}
    filename = next(
        (name for name in spec["weight_filenames"] if name in available), None
    )
    if filename is None:
        raise RuntimeError(
            f"No known OpenCLIP weight file found in {spec['repo_id']} "
            f"at revision {spec['revision']}. Available files: {sorted(available)}"
        )

    print(f"CLAP2 XS: {filename}")
    path = download(
        repo_id=spec["repo_id"],
        filename=filename,
        revision=spec["revision"],
    )
    print(f"  cached at {path}")


def main() -> int:
    lock = load_lock()
    choices = [*lock["stable_audio_3"]["bundles"], "all"]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--bundle", choices=choices, default="sm-music",
        help="Stable Audio MLX bundle to cache (default: sm-music).",
    )
    parser.add_argument(
        "--skip-clap", action="store_true",
        help="Do not prefetch the CLAP2 XS embedding model.",
    )
    args = parser.parse_args()

    api, download = hub_api()
    try:
        download_stable_audio(lock, args.bundle, api, download)
        if not args.skip_clap:
            download_clap(lock, api, download)
    except Exception as exc:
        print(f"Model download failed: {exc}", file=sys.stderr)
        print(
            "If Hugging Face requests authentication, run `hf auth login` "
            "and accept the model terms in its model card.",
            file=sys.stderr,
        )
        return 1

    print("Model files are in the Hugging Face cache; none were copied into Git.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
