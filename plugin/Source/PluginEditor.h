#pragma once

#include <JuceHeader.h>
#include "PluginProcessor.h"

class DrumSamplerAudioProcessorEditor final : public juce::AudioProcessorEditor,
                                              private juce::Timer
{
public:
    explicit DrumSamplerAudioProcessorEditor (DrumSamplerAudioProcessor&);
    ~DrumSamplerAudioProcessorEditor() override;

    void paint (juce::Graphics&) override;
    void resized() override;

    const juce::Array<juce::var>& getPendingClusters() const { return pendingClusters; }
    const juce::Array<juce::var>& getLockedClusters() const { return lockedClusters; }
    const juce::SparseSet<int>& getSelectedPendingRows() const { return selectedPendingRows; }
    bool isPendingRowSelected (int row) const { return selectedPendingRows.contains (row); }
    const juce::String& getPresetName() const { return currentPresetName; }
    juce::String pendingRowText (int row) const;
    juce::String lockedRowText (int row) const;
    void setPresetName (const juce::String&);
    void togglePendingRowSelection (int row);
    void clearPendingSelection();
    void requestGenerate (const juce::String& style, const juce::String& pieces,
                          int bars, int bpm, int seed, int steps);
    void requestLockSelected (const juce::SparseSet<int>& rows);
    void requestPreview (int row);
    void requestLockedPreview (int row);
    void discardPending();
    void renameLocked (int row);
    void moveLocked (int row, int direction);
    void deleteLocked (int row);
    void addSelectedClusterToOtherKit (int row);
    void clearKit();
    void savePreset();
    void loadPreset();
    void refreshPages();
    bool isBusy() const { return busy; }
    DrumSamplerAudioProcessor& getProcessor() { return samplerProcessor; }

private:
    class Page;
    class SamplerPage;
    class LockedPage;
    class GenerationPage;

    void timerCallback() override;
    void launchBackend (juce::var request, const juce::String& operation, bool suspendSampler);
    void consumeWorkerOutput();
    void handleBackendMessage (const juce::String& line);
    void setBusy (bool shouldBeBusy, const juce::String& message);
    void appendConsole (const juce::String& message);
    void applyLockedClusters (const juce::Array<juce::var>& clusters);
    void savePresetToFile (const juce::File& file);
    void showPresetBrowser (int clusterToAppend = -1);
    void appendClusterToPreset (int clusterIndex, const juce::File& file);
    juce::var clusterWithCurrentPadSettings (int index) const;
    void storeEditorState();
    void clearKitNow();
    bool buildProcessorClusters (const juce::Array<juce::var>& source,
                                 std::vector<DrumCluster>& result, juce::String& error);
    static juce::var makeObject();
    static juce::var getProperty (const juce::var&, const juce::Identifier&);

    DrumSamplerAudioProcessor& samplerProcessor;
    juce::TabbedComponent tabs { juce::TabbedButtonBar::TabsAtTop };
    juce::TextButton consoleToggle { "Show Console" };
    juce::Label titleLabel;
    juce::Label globalStatus;
    juce::TextEditor console;
    SamplerPage* samplerPage = nullptr;
    LockedPage* lockedPage = nullptr;
    GenerationPage* generationPage = nullptr;
    juce::Array<juce::var> pendingClusters;
    juce::Array<juce::var> lockedClusters;
    juce::SparseSet<int> selectedPendingRows;
    std::unique_ptr<juce::AlertWindow> activeAlert;
    juce::String currentOperation;
    juce::String pendingStyleWords;
    juce::String currentPresetName;
    juce::String currentPresetPath;
    int pendingSeed = 1235;
    int pendingSteps = 8;
    juce::String statusMessage { "Load a preset or generate and lock clusters to arm the sampler." };
    bool busy = false;
    bool showConsole = false;
    bool backendResultReceived = false;
    bool samplerWasArmed = false;
    bool clearAfterPresetSave = false;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (DrumSamplerAudioProcessorEditor)
};
