#pragma once

#include <JuceHeader.h>
#include <array>
#include <atomic>
#include <mutex>
#include <random>
#include <vector>

struct DrumAudioVersion
{
    std::vector<float> left;
    std::vector<float> right;
};

struct DrumHit
{
    DrumAudioVersion original;
    DrumAudioVersion soft;
    DrumAudioVersion loud;
    int memberIndex = 0;
    int sourceHitIndex = 0;
    std::array<int, 3> peakDelaysSamples {};
    int alignedPeakSample = 0;
};

struct DrumBiquadCoefficients
{
    float b0 = 1.0f, b1 = 0.0f, b2 = 0.0f;
    float a1 = 0.0f, a2 = 0.0f;
};

struct DrumPadSettings
{
    float volumeDb = 0.0f;
    float attack = 0.5f;
    float velocitySensitivity = 1.0f;
    bool randomizeHits = true;
    bool receiveNoteOff = false;
    bool highPassEnabled = false;
    float highPassFrequency = 20.0f;
    float highPassQ = 0.707f;
    bool lowPassEnabled = false;
    float lowPassFrequency = 18000.0f;
    float lowPassQ = 0.707f;
    DrumBiquadCoefficients highPass;
    DrumBiquadCoefficients lowPass;
};

void alignDrumClusterPeaks (std::vector<DrumHit>& hits);

struct DrumCluster
{
    juce::String uid;
    juce::String name;
    juce::String piece;
    juce::String sourceClusterId;
    juce::String sourceRunDir;
    int clusterSize = 0;
    std::vector<DrumHit> bank;
};

class DrumSamplerAudioProcessor final : public juce::AudioProcessor,
                                        private juce::Timer
{
public:
    DrumSamplerAudioProcessor();
    ~DrumSamplerAudioProcessor() override;

    void prepareToPlay (double sampleRate, int samplesPerBlock) override;
    void releaseResources() override;
    bool isBusesLayoutSupported (const BusesLayout& layouts) const override;
    void processBlock (juce::AudioBuffer<float>&, juce::MidiBuffer&) override;

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const juce::String getName() const override { return "Drum Shed"; }
    bool acceptsMidi() const override { return true; }
    bool producesMidi() const override { return false; }
    bool isMidiEffect() const override { return false; }
    double getTailLengthSeconds() const override { return 5.0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return {}; }
    void changeProgramName (int, const juce::String&) override {}
    void getStateInformation (juce::MemoryBlock&) override;
    void setStateInformation (const void*, int) override;

    void replaceLockedClusters (std::vector<DrumCluster> clusters);
    void triggerPadFromUi (int note, int velocity = 100);
    void releasePadFromUi (int note);
    int getPadState (int padIndex) const;
    DrumPadSettings getPadSettings (int midiNote) const;
    void setPadSettings (int midiNote, const DrumPadSettings& settings);
    void resetPadSettings();
    bool isArmed() const { return armed.load(); }
    void setArmed (bool shouldArm) { armed.store (shouldArm); }
    void setPreviewHits (std::vector<DrumHit> hits);
    void clearPreview();
    void setEditorStateJson (const juce::String& json);
    juce::String getEditorStateJson() const;
    bool startBackendProcess (const juce::StringArray& arguments, const juce::File& requestFile);
    juce::StringArray collectBackendMessages();
    bool isBackendProcessRunning();

private:
    struct BiquadState
    {
        float x1 = 0.0f, x2 = 0.0f;
        float y1 = 0.0f, y2 = 0.0f;
    };

    struct Voice
    {
        const DrumHit* hit = nullptr;
        double position = 0.0;
        float gain = 0.0f;
        float expression = 0.5f;
        float attack = 0.5f;
        int note = -1;
        int releaseRemaining = -1;
        bool active = false;
        bool preview = false;
        bool stopOnNoteOff = false;
        BiquadState highPassLeft, highPassRight;
        BiquadState lowPassLeft, lowPassRight;
    };

    void noteOn (int note, int velocity);
    void noteOff (int note);
    void timerCallback() override;
    void pumpBackendProcess();
    void renderRange (juce::AudioBuffer<float>& output, int start, int end);
    void launchPreviewIfReady();
    static float sampleVersion (const DrumAudioVersion& audio, double position, int channel);
    static DrumBiquadCoefficients makeBiquad (bool highPass, float frequency, float q, double sampleRate);
    static float processBiquad (float input, BiquadState& state, const DrumBiquadCoefficients& coefficients);
    void recalculateFilterCoefficients (DrumPadSettings& settings);

    mutable std::mutex audioMutex;
    std::vector<DrumCluster> lockedClusters;
    std::vector<DrumHit> previewHits;
    std::array<Voice, 128> voices {};
    std::array<std::atomic<int>, 128> pendingUiOn {};
    std::array<std::atomic<int>, 128> pendingUiOff {};
    std::array<std::atomic<int>, 16> padStates {};
    std::array<DrumPadSettings, 128 - 36> padSettings {};
    juce::String editorStateJson;
    juce::ChildProcess backendProcess;
    juce::File backendRequestFile;
    juce::String backendOutputBuffer;
    juce::StringArray backendMessages;
    mutable std::mutex backendMutex;
    std::atomic<bool> armed { false };
    std::uint32_t randomState = 0x9e3779b9u;
    double hostSampleRate = 44100.0;
    int releaseSamples = 1323;
    int nextPreviewHit = 0;
    int previewDelaySamples = 0;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (DrumSamplerAudioProcessor)
};
