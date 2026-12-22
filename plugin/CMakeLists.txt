cmake_minimum_required(VERSION 3.22)

project(StableAudioDrumSampler VERSION 0.1.1)

if(APPLE AND NOT DEFINED CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "12.0" CACHE STRING "Minimum supported macOS version")
endif()

set(DRUMSHED_ROOT "${CMAKE_CURRENT_LIST_DIR}/..")
set(JUCE_SOURCE_DIR "${DRUMSHED_ROOT}/third_party/JUCE" CACHE PATH
    "Path to the JUCE source checkout")
if(NOT EXISTS "${JUCE_SOURCE_DIR}/CMakeLists.txt")
    message(FATAL_ERROR
        "JUCE source not found at ${JUCE_SOURCE_DIR}. Run git submodule update --init --recursive.")
endif()
add_subdirectory("${JUCE_SOURCE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/JUCE")

set(DRUM_UI_PYTHON "${DRUMSHED_ROOT}/.venv/bin/python" CACHE FILEPATH
    "Python interpreter with DrumShed runtime dependencies installed")
if(NOT EXISTS "${DRUM_UI_PYTHON}")
    message(FATAL_ERROR
        "Python runtime not found at ${DRUM_UI_PYTHON}. Run ./scripts/setup.sh or set DRUM_UI_PYTHON.")
endif()
set(DRUM_BACKEND_SCRIPT "${DRUMSHED_ROOT}/python/backend.py")

juce_add_plugin(StableAudioDrumSampler
    COMPANY_NAME "Weslooper"
    BUNDLE_ID "com.weslooper.stableaudiodrumsampler"
    PLUGIN_MANUFACTURER_CODE Wslo
    PLUGIN_CODE Drm1
    PRODUCT_NAME "Stable Audio Drum Sampler"
    DESCRIPTION "Prompt-generated drum clusters with velocity expressions"
    FORMATS AU VST3 Standalone
    IS_SYNTH TRUE
    NEEDS_MIDI_INPUT TRUE
    NEEDS_MIDI_OUTPUT FALSE
    AU_MAIN_TYPE kAudioUnitType_MusicDevice
    COPY_PLUGIN_AFTER_BUILD FALSE
)

juce_generate_juce_header(StableAudioDrumSampler)

target_sources(StableAudioDrumSampler
    PRIVATE
        Source/PluginProcessor.cpp
        Source/PluginProcessor.h
        Source/PluginEditor.cpp
        Source/PluginEditor.h
)

target_compile_features(StableAudioDrumSampler PRIVATE cxx_std_17)
target_compile_definitions(StableAudioDrumSampler
    PRIVATE
        JUCE_WEB_BROWSER=0
        JUCE_USE_CURL=0
        DRUM_SAMPLER_PYTHON_PATH="${DRUM_UI_PYTHON}"
        DRUM_SAMPLER_BACKEND_PATH="${DRUM_BACKEND_SCRIPT}"
)

target_link_libraries(StableAudioDrumSampler
    PRIVATE
        juce::juce_audio_utils
        juce::juce_audio_processors
        juce::juce_audio_formats
        juce::juce_audio_devices
        juce::juce_audio_basics
        juce::juce_gui_extra
        juce::juce_gui_basics
        juce::juce_graphics
        juce::juce_events
        juce::juce_data_structures
        juce::juce_core
        juce::juce_recommended_config_flags
        juce::juce_recommended_warning_flags
)
