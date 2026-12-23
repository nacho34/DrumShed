#!/usr/bin/env bash
set -euo pipefail

DRUMSHED_ROOT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
DRUMSHED_BUILD_DIR="$DRUMSHED_ROOT_DIR/build"
DRUMSHED_AU_NAME="Drum Shed.component"
DRUMSHED_AU_LEGACY_NAME="Stable Audio Drum Sampler.component"
DRUMSHED_AU_SOURCE="$DRUMSHED_BUILD_DIR/StableAudioDrumSampler_artefacts/Release/AU/$DRUMSHED_AU_NAME"
DRUMSHED_AU_DIR="$HOME/Library/Audio/Plug-Ins/Components"
DRUMSHED_AU_DEST="$DRUMSHED_AU_DIR/$DRUMSHED_AU_NAME"
DRUMSHED_AU_LEGACY_DEST="$DRUMSHED_AU_DIR/$DRUMSHED_AU_LEGACY_NAME"
DRUMSHED_BUILD_JOBS="${DRUMSHED_BUILD_JOBS:-4}"

if [[ ! -d "$DRUMSHED_ROOT_DIR/.git" && ! -f "$DRUMSHED_ROOT_DIR/.git" ]]; then
    echo "DrumShed Git metadata was not found at $DRUMSHED_ROOT_DIR." >&2
    exit 1
fi

echo "Updating DrumShed from GitHub..."
git -C "$DRUMSHED_ROOT_DIR" pull --ff-only
git -C "$DRUMSHED_ROOT_DIR" submodule update --init --recursive
python3 "$DRUMSHED_ROOT_DIR/scripts/apply_stable_audio_patch.py"

if [[ ! -f "$DRUMSHED_BUILD_DIR/CMakeCache.txt" ]]; then
    if [[ ! -x "$DRUMSHED_ROOT_DIR/.venv/bin/python" ]]; then
        echo "Build is not configured. Run ./scripts/setup.sh first." >&2
        exit 1
    fi
    cmake -S "$DRUMSHED_ROOT_DIR/plugin" -B "$DRUMSHED_BUILD_DIR" \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_OSX_ARCHITECTURES=arm64 \
        -DDRUM_UI_PYTHON="$DRUMSHED_ROOT_DIR/.venv/bin/python"
fi

echo "Building the Audio Unit..."
cmake --build "$DRUMSHED_BUILD_DIR" \
    --target StableAudioDrumSampler_AU \
    --parallel "$DRUMSHED_BUILD_JOBS"

if [[ ! -d "$DRUMSHED_AU_SOURCE" ]]; then
    echo "Built AU component not found at $DRUMSHED_AU_SOURCE." >&2
    exit 1
fi

mkdir -p "$DRUMSHED_AU_DIR"
DRUMSHED_AU_STAGE_DIR="$(mktemp -d "$DRUMSHED_AU_DIR/.drumshed-stage.XXXXXX")"
DRUMSHED_AU_STAGE="$DRUMSHED_AU_STAGE_DIR/$DRUMSHED_AU_NAME"
ditto "$DRUMSHED_AU_SOURCE" "$DRUMSHED_AU_STAGE"

DRUMSHED_AU_BACKUP=""
DRUMSHED_AU_LEGACY_BACKUP=""
DRUMSHED_BACKUP_TIMESTAMP="$(date +%Y%m%d-%H%M%S)"
if [[ -e "$DRUMSHED_AU_DEST" ]]; then
    DRUMSHED_AU_BACKUP="$DRUMSHED_AU_DEST.backup.$DRUMSHED_BACKUP_TIMESTAMP"
    mv "$DRUMSHED_AU_DEST" "$DRUMSHED_AU_BACKUP"
fi

if [[ -e "$DRUMSHED_AU_LEGACY_DEST" ]]; then
    DRUMSHED_AU_LEGACY_BACKUP="$DRUMSHED_AU_LEGACY_DEST.backup.$DRUMSHED_BACKUP_TIMESTAMP"
    if ! mv "$DRUMSHED_AU_LEGACY_DEST" "$DRUMSHED_AU_LEGACY_BACKUP"; then
        if [[ -n "$DRUMSHED_AU_BACKUP" && ! -e "$DRUMSHED_AU_DEST" ]]; then
            mv "$DRUMSHED_AU_BACKUP" "$DRUMSHED_AU_DEST"
        fi
        echo "Could not move the previous Stable Audio Drum Sampler component." >&2
        exit 1
    fi
fi

if mv "$DRUMSHED_AU_STAGE" "$DRUMSHED_AU_DEST"; then
    rmdir "$DRUMSHED_AU_STAGE_DIR"
else
    if [[ -n "$DRUMSHED_AU_BACKUP" && ! -e "$DRUMSHED_AU_DEST" ]]; then
        mv "$DRUMSHED_AU_BACKUP" "$DRUMSHED_AU_DEST"
    fi
    if [[ -n "$DRUMSHED_AU_LEGACY_BACKUP" && ! -e "$DRUMSHED_AU_LEGACY_DEST" ]]; then
        mv "$DRUMSHED_AU_LEGACY_BACKUP" "$DRUMSHED_AU_LEGACY_DEST"
    fi
    echo "Could not install the new AU component." >&2
    exit 1
fi

echo "Installed: $DRUMSHED_AU_DEST"
if [[ -n "$DRUMSHED_AU_BACKUP" ]]; then
    echo "Previous component backup: $DRUMSHED_AU_BACKUP"
fi
if [[ -n "$DRUMSHED_AU_LEGACY_BACKUP" ]]; then
    echo "Renamed component backup: $DRUMSHED_AU_LEGACY_BACKUP"
fi
echo "Reopen Logic Pro and rescan the Audio Unit if needed."
