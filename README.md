# DrumShed

DrumShed is a Stable Audio based drum-kit builder with a JUCE MIDI sampler, a
Python generation and clustering workflow, and Jupyter prototypes for drum hit
expression and latent-space blending.

## Repository layout

```text
plugin/                  JUCE instrument plugin
python/                  UI and Python-to-JUCE backend
prototypes/notebooks/    generation, clustering, expression, and MIDI notebooks
presets/                 starter sampler-kit ZIPs
third_party/JUCE/        JUCE 8.0.4 submodule
third_party/stable-audio-3/
                         pinned Stable Audio source submodule and local patch
scripts/                 setup and model-cache commands
output/                  generated loops, hits, manifests, and UI runs (ignored)
```

The plugin stores named kits and generated audio under
`~/Library/Application Support/Wesley Studios/Drum Shed/`. Saved kits are in
`Kits/`; generated files used by in-progress batches are in `Output/`. Plugin
instances also serialize locked kit audio, per-pad DSP settings, and pending
cluster selections into the host project state, so the kit remains available
when the editor is closed or Logic is reopened. Generation workers belong to
the plugin processor and keep running if the editor window is closed while
Logic stays open.

The Stable Audio checkout is pinned to commit `4007b6f2987bcb760626c2b4ae3e3541753984e9`.
DrumShed-specific CLI changes are stored in
`patches/stable-audio-3/local-overrides.patch`; the submodule's Git ignore rules
also exclude generated output and downloaded MLX checkpoint files.

## Setup

Clone with submodules, or initialize them in this checkout:

```sh
git submodule update --init --recursive
./scripts/setup.sh
```

The setup script creates a project Python environment, installs the Stable
Audio MLX environment, and downloads the default `sm-music` bundle plus CLAP2
XS into the Hugging Face cache. The cache normally lives under
`~/.cache/huggingface/hub`; `HF_HOME` or `HF_HUB_CACHE` can point it elsewhere.
Weights are not stored in Git. The Stable Audio runtime may create ignored
symlinks inside its submodule after the files are cached.

To prefetch another Stable Audio bundle later:

```sh
.venv/bin/python scripts/download_models.py --bundle sm-sfx
.venv/bin/python scripts/download_models.py --bundle medium
```

Model IDs, Hub revisions, and the Stable Audio file manifest live in
`models.lock.json`. Both current revisions are `main`, so they follow the
upstream Hub repositories; replace those values with commit IDs when freezing a
release. The Stable Audio MLX runtime defaults to `sm-music` and `same-s`.

## Build the AU plugin

The current plugin build targets macOS and Apple Silicon:

```sh
cmake -S plugin -B build \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_OSX_ARCHITECTURES=arm64
cmake --build build --target StableAudioDrumSampler_AU -j 4
```

The AU component is built under:

```text
build/StableAudioDrumSampler_artefacts/Release/AU/Drum Shed.component
```

Build the standalone app with `--target StableAudioDrumSampler_Standalone`.
The Python interpreter can be overridden at CMake configure time with
`-DDRUM_UI_PYTHON=/path/to/python`.

## Update the installed Logic component

Close Logic Pro, then run this from any directory:

```sh
/path/to/DrumShed/scripts/update_logic_component.sh
```

The script pulls the latest `main`, updates submodules, applies the Stable
Audio patch, builds the AU, and installs it under
`~/Library/Audio/Plug-Ins/Components/`. If a component is already installed,
the script keeps it as a timestamped backup. Set `DRUMSHED_BUILD_JOBS` to
change the build parallelism; it defaults to 4.

## Prototypes

Open the notebooks under `prototypes/notebooks/` from this repository. Their
code writes generated audio, manifests, and intermediate data under `output/`.
Notebook cell outputs were cleared when the notebooks were copied so they do
not embed machine-specific paths or generated media.

## Third-party licenses and model terms

- **DrumShed code:** this repository does not currently declare an overall
  license for its own source. The licenses below apply to their respective
  third-party components and do not grant a license to DrumShed code.
- **Stable Audio 3 source:** the submodule source is MIT licensed; see
  `third_party/stable-audio-3/LICENSE`. **Stable Audio 3 model weights** use the
  Stability AI Community License. Stability points commercial users to its
  current [license terms](https://stability.ai/license); weights are downloaded
  at setup and are not redistributed in this repository. The model ID is
  `stabilityai/stable-audio-3-optimized`.
- **T5Gemma:** the Stable Audio MLX bundle contains the converted
  `t5gemma_f16.npz` checkpoint. Its underlying T5Gemma model is identified as
  `google/t5gemma-b-b-ul2` and is subject to Google's
  [Gemma Terms of Use](https://ai.google.dev/gemma/terms), separate from the
  Stable Audio source-code license.
- **CLAP2 XS:** DrumShed uses OpenCLIP's `naflexclap_xs` model with pretrained
  tag `laion_audio_xl_s1b`, from
  [`laion/clap2-xs-audioxl-s1B`](https://huggingface.co/laion/clap2-xs-audioxl-s1B).
  The CLAP2 model weights are Apache 2.0 licensed according to the
  [OpenCLIP CLAP2 release notes](https://github.com/mlfoundations/open_clip/releases).
  OpenCLIP's code is MIT licensed; see its
  [license file](https://github.com/mlfoundations/open_clip/blob/main/LICENSE).
- **JUCE 8.0.4:** JUCE is available under AGPLv3 or a commercial JUCE license.
  See the pinned submodule's `third_party/JUCE/LICENSE.md` and the current
  [JUCE 8 EULA](https://juce.com/legal/juce-8-licence/). The plugin uses JUCE
  modules, so choose a license path that covers the way you build and
  distribute it. JUCE's license file lists its bundled third-party components
  and their notices.
- **Starter kit presets:** the ZIP files in `presets/` contain generated audio
  samples. Their redistribution follows the applicable model terms and any
  rights in the source material used to make them.

The runtime Python packages each have their own licenses. They are installed
from `requirements.txt` and are not vendored as source here.
