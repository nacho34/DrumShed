#!/usr/bin/env bash
set -euo pipefail

DRUMSHED_ROOT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
MODEL_MLX_DIR="$DRUMSHED_ROOT_DIR/third_party/stable-audio-3/optimized/mlx"

if [[ ! -f "$MODEL_MLX_DIR/install.sh" ]]; then
    echo "Stable Audio 3 submodule is missing. Run git submodule update --init --recursive." >&2
    exit 1
fi

python3 "$DRUMSHED_ROOT_DIR/scripts/apply_stable_audio_patch.py"

python3 -m venv "$DRUMSHED_ROOT_DIR/.venv"
"$DRUMSHED_ROOT_DIR/.venv/bin/python" -m pip install --upgrade pip
"$DRUMSHED_ROOT_DIR/.venv/bin/python" -m pip install -r "$DRUMSHED_ROOT_DIR/requirements.txt"

# The plugin's Python worker imports the Stable Audio Gradio pipeline. The
# upstream installer creates an isolated MLX environment under the submodule.
"$MODEL_MLX_DIR/install.sh" --python 3.11
"$MODEL_MLX_DIR/.venv/bin/python" -m pip install -r "$MODEL_MLX_DIR/requirements-gradio.txt"

# Cache the default sm-music model bundle and CLAP2 XS outside the Git worktree.
"$DRUMSHED_ROOT_DIR/.venv/bin/python" "$DRUMSHED_ROOT_DIR/scripts/download_models.py" \
    --bundle sm-music

echo "Setup complete. Configure and build the plugin from the DrumShed root."
