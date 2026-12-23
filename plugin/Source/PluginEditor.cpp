#include "PluginEditor.h"

#include <algorithm>
#include <cmath>
#include <functional>

namespace
{
constexpr int midiBaseNote = 36;
constexpr int padCount = 16;

juce::var property (const juce::var& object, const juce::Identifier& name)
{
    return object.getProperty (name, juce::var());
}

juce::String stringProperty (const juce::var& object, const juce::Identifier& name,
                             const juce::String& fallback = {})
{
    const auto value = property (object, name);
    return value.isVoid() ? fallback : value.toString();
}

std::unique_ptr<juce::AudioFormatReader> openAudioReader (const juce::File& file)
{
    static juce::AudioFormatManager formats;
    static std::once_flag registration;
    std::call_once (registration, [] { formats.registerBasicFormats(); });
    return std::unique_ptr<juce::AudioFormatReader> (formats.createReaderFor (file));
}

juce::File drumShedDataDirectory()
{
    return juce::File::getSpecialLocation (juce::File::userApplicationDataDirectory)
        .getChildFile ("Application Support")
        .getChildFile ("Wesley Studios")
        .getChildFile ("Drum Shed");
}

juce::File drumShedPresetDirectory()
{
    return drumShedDataDirectory().getChildFile ("Kits");
}

bool readAudio (const juce::File& file, DrumAudioVersion& output, juce::String& error)
{
    auto reader = openAudioReader (file);
    if (reader == nullptr)
    {
        error = "Could not read WAV file: " + file.getFullPathName();
        return false;
    }
    const auto frames = static_cast<int> (juce::jlimit<juce::int64> (
        1, static_cast<juce::int64> (reader->sampleRate * 60.0), reader->lengthInSamples));
    juce::AudioBuffer<float> buffer (2, frames);
    buffer.clear();
    if (! reader->read (&buffer, 0, frames, 0, true, true))
    {
        error = "Could not decode WAV file: " + file.getFullPathName();
        return false;
    }
    output.left.assign (buffer.getReadPointer (0), buffer.getReadPointer (0) + frames);
    output.right.assign (buffer.getReadPointer (1), buffer.getReadPointer (1) + frames);
    return true;
}

juce::var objectWith (std::initializer_list<std::pair<juce::Identifier, juce::var>> properties)
{
    auto object = juce::var (new juce::DynamicObject());
    for (const auto& entry : properties)
        object.getDynamicObject()->setProperty (entry.first, entry.second);
    return object;
}

class ClusterRows final : public juce::ListBoxModel
{
public:
    std::function<int()> rowCount;
    std::function<juce::String(int)> rowText;
    std::function<bool(int)> rowIsChecked;
    std::function<void(int, int)> rowClicked;
    std::function<void()> selectionChanged;
    bool showPlayButton = false;

    int getNumRows() override { return rowCount ? rowCount() : 0; }

    void paintListBoxItem (int row, juce::Graphics& graphics, int width, int height,
                           bool selected) override
    {
        const auto checked = rowIsChecked ? rowIsChecked (row) : selected;
        const auto hasCheckbox = static_cast<bool> (rowIsChecked);
        const auto rowBounds = juce::Rectangle<int> (0, 0, width, height);
        graphics.fillAll (checked ? juce::Colour (0xff315c57) : juce::Colour (0xff242a2c));

        auto textBounds = rowBounds.reduced (10, 0);
        if (hasCheckbox)
        {
            auto checkbox = juce::Rectangle<int> (10, (height - 17) / 2, 17, 17);
            graphics.setColour (checked ? juce::Colour (0xff70c2ae) : juce::Colour (0xff465356));
            graphics.fillRoundedRectangle (checkbox.toFloat(), 3.0f);
            graphics.setColour (checked ? juce::Colour (0xff15312c) : juce::Colour (0xffaab9b6));
            graphics.drawRoundedRectangle (checkbox.toFloat(), 3.0f, 1.2f);
            if (checked)
            {
                juce::Path tick;
                tick.startNewSubPath (checkbox.getX() + 4.0f, checkbox.getCentreY());
                tick.lineTo (checkbox.getX() + 7.0f, checkbox.getBottom() - 4.0f);
                tick.lineTo (checkbox.getRight() - 3.0f, checkbox.getY() + 4.0f);
                graphics.setColour (juce::Colour (0xff15312c));
                graphics.strokePath (tick, juce::PathStrokeType (2.0f));
            }
            textBounds.setX (36);
        }
        textBounds.setRight (width - (showPlayButton ? 42 : 10));
        graphics.setColour (checked ? juce::Colours::white : juce::Colour (0xffd5dddd));
        graphics.setFont (juce::Font (juce::FontOptions (14.0f)));
        graphics.drawText (rowText ? rowText (row) : juce::String(),
                           textBounds, juce::Justification::centredLeft, true);

        if (showPlayButton)
        {
            const auto playBounds = juce::Rectangle<int> (width - 34, 5, 28, height - 10);
            graphics.setColour (juce::Colour (0xff425153));
            graphics.fillRoundedRectangle (playBounds.toFloat(), 5.0f);
            graphics.setColour (juce::Colour (0xffe5eceb));
            juce::Path playIcon;
            playIcon.addTriangle (playBounds.getX() + 10.0f, playBounds.getY() + 6.0f,
                                  playBounds.getX() + 10.0f, playBounds.getBottom() - 6.0f,
                                  playBounds.getRight() - 6.0f, playBounds.getCentreY());
            graphics.fillPath (playIcon);
        }
    }

    void selectedRowsChanged (int) override
    {
        if (selectionChanged) selectionChanged();
    }

    void listBoxItemClicked (int row, const juce::MouseEvent& event) override
    {
        if (rowClicked) rowClicked (row, event.getPosition().x);
    }
};

class DrumPad final : public juce::TextButton
{
public:
    DrumPad (DrumSamplerAudioProcessor& owner, int midiNote, std::function<void (int)> onSelected)
        : processor (owner), note (midiNote), selectedCallback (std::move (onSelected))
    {
        setClickingTogglesState (false);
        setColour (juce::TextButton::textColourOffId, juce::Colour (0xffe5eceb));
        setColour (juce::TextButton::textColourOnId, juce::Colours::white);
        setColour (juce::TextButton::buttonColourId, juce::Colour (0xff293235));
        setColour (juce::TextButton::buttonOnColourId, juce::Colour (0xffdc8e43));
    }

    void setActive (bool shouldBeActive)
    {
        if (active != shouldBeActive)
        {
            active = shouldBeActive;
            repaint();
        }
    }

    void paintButton (juce::Graphics& graphics, bool, bool) override
    {
        const auto bounds = getLocalBounds().toFloat().reduced (3.0f);
        graphics.setColour (active ? juce::Colour (0xffdc8e43) : juce::Colour (0xff293235));
        graphics.fillRoundedRectangle (bounds, 9.0f);
        graphics.setColour (active ? juce::Colour (0xffffd8ae) : juce::Colour (0xff536366));
        graphics.drawRoundedRectangle (bounds, 9.0f, 1.4f);
        graphics.setColour (active ? juce::Colours::white : juce::Colour (0xffe5eceb));
        graphics.setFont (juce::Font (juce::FontOptions (14.0f, juce::Font::bold)));
        graphics.drawFittedText (getButtonText(), getLocalBounds().reduced (6).withHeight (28),
                                 juce::Justification::centred, 2);
    }

    void setMapped (bool mapped)
    {
        setEnabled (mapped);
    }

    void mouseDown (const juce::MouseEvent& event) override
    {
        if (isEnabled())
        {
            if (selectedCallback) selectedCallback (note - 36);
            processor.triggerPadFromUi (note, 100);
        }
        juce::TextButton::mouseDown (event);
    }

    void mouseUp (const juce::MouseEvent& event) override
    {
        processor.releasePadFromUi (note);
        juce::TextButton::mouseUp (event);
    }

private:
    DrumSamplerAudioProcessor& processor;
    int note;
    std::function<void (int)> selectedCallback;
    bool active = false;
};

void styleTextEditor (juce::TextEditor& editor)
{
    editor.setColour (juce::TextEditor::backgroundColourId, juce::Colour (0xff1d2224));
    editor.setColour (juce::TextEditor::textColourId, juce::Colour (0xffe5eceb));
    editor.setColour (juce::TextEditor::outlineColourId, juce::Colour (0xff465356));
    editor.setColour (juce::TextEditor::focusedOutlineColourId, juce::Colour (0xff6db9a9));
}
}

class DrumSamplerAudioProcessorEditor::Page : public juce::Component
{
public:
    explicit Page (DrumSamplerAudioProcessorEditor& owner) : editor (owner) {}
    virtual void refresh() {}
protected:
    DrumSamplerAudioProcessorEditor& editor;
};

class DrumSamplerAudioProcessorEditor::SamplerPage final : public Page
{
public:
    explicit SamplerPage (DrumSamplerAudioProcessorEditor& owner) : Page (owner)
    {
        status.setJustificationType (juce::Justification::centredLeft);
        status.setColour (juce::Label::textColourId, juce::Colour (0xffc3d1cf));
        addAndMakeVisible (status);
        savePresetButton.onClick = [this] { editor.savePreset(); };
        loadPresetButton.onClick = [this] { editor.loadPreset(); };
        presetName.setTextToShowWhenEmpty ("Kit name", juce::Colour (0xff889795));
        presetName.setText (editor.getPresetName(), juce::dontSendNotification);
        presetName.setTooltip ("Name used when saving this kit in the Drum Shed kits folder");
        styleTextEditor (presetName);
        presetName.onTextChange = [this] { editor.setPresetName (presetName.getText()); };
        addAndMakeVisible (presetName);
        addAndMakeVisible (savePresetButton);
        addAndMakeVisible (loadPresetButton);
        filterGroup.setText ("Per-pad mix and filters");
        addAndMakeVisible (filterGroup);
        filterPadLabel.setJustificationType (juce::Justification::centredLeft);
        filterPadLabel.setColour (juce::Label::textColourId, juce::Colour (0xffe0e8e7));
        addAndMakeVisible (filterPadLabel);

        setupMixSlider (volumeDb, -60.0, 6.0, 0.0, 0.1);
        volumeDb.setTextValueSuffix (" dB");
        volumeDb.setTooltip ("-60 dB is mute; 0 dB is unity; maximum is +6 dB");
        setupMixSlider (attack, 0.0, 100.0, 50.0, 1.0);
        attack.setTextValueSuffix (" %");
        attack.setTooltip ("0% smooths the onset, 50% is unchanged, 100% boosts the aligned peak");
        setupMixSlider (velocitySensitivity, 0.0, 100.0, 100.0, 1.0);
        velocitySensitivity.setTextValueSuffix (" %");
        velocitySensitivity.setTooltip ("0% fixes expression and gain at 50%; 100% uses the full MIDI velocity range");
        addAndMakeVisible (volumeLabel); addAndMakeVisible (volumeDb);
        addAndMakeVisible (attackLabel); addAndMakeVisible (attack);
        addAndMakeVisible (sensitivityLabel); addAndMakeVisible (velocitySensitivity);
        volumeLabel.setText ("Volume", juce::dontSendNotification);
        attackLabel.setText ("Attack", juce::dontSendNotification);
        sensitivityLabel.setText ("Velocity sensitivity", juce::dontSendNotification);
        randomize.setButtonText ("Randomize hit on each press");
        randomize.setTooltip ("When off, always play the first hit in the cluster");
        addAndMakeVisible (randomize);
        receiveNoteOff.setButtonText ("Receive note-off messages");
        receiveNoteOff.setTooltip ("When checked, releasing the MIDI key fades out the sample as it does now");
        addAndMakeVisible (receiveNoteOff);

        highPassToggle.setButtonText ("High-pass");
        lowPassToggle.setButtonText ("Low-pass");
        addAndMakeVisible (highPassToggle); addAndMakeVisible (lowPassToggle);
        setupFilterSlider (highPassFrequency, 20.0, 20000.0, 800.0, true);
        setupFilterSlider (highPassQ, 0.1, 10.0, 0.707, false);
        setupFilterSlider (lowPassFrequency, 20.0, 20000.0, 18000.0, true);
        setupFilterSlider (lowPassQ, 0.1, 10.0, 0.707, false);
        addAndMakeVisible (highPassFrequencyLabel); addAndMakeVisible (highPassFrequency);
        addAndMakeVisible (highPassQLabel); addAndMakeVisible (highPassQ);
        addAndMakeVisible (lowPassFrequencyLabel); addAndMakeVisible (lowPassFrequency);
        addAndMakeVisible (lowPassQLabel); addAndMakeVisible (lowPassQ);
        highPassFrequencyLabel.setText ("Frequency", juce::dontSendNotification);
        highPassQLabel.setText ("Q", juce::dontSendNotification);
        lowPassFrequencyLabel.setText ("Frequency", juce::dontSendNotification);
        lowPassQLabel.setText ("Q", juce::dontSendNotification);
        for (auto* label : { &volumeLabel, &attackLabel, &sensitivityLabel,
                             &highPassFrequencyLabel, &highPassQLabel, &lowPassFrequencyLabel, &lowPassQLabel })
        {
            label->setColour (juce::Label::textColourId, juce::Colour (0xffb8c6c4));
            label->setJustificationType (juce::Justification::centredLeft);
        }
        volumeDb.onValueChange = [this] { sendMixSettings(); };
        attack.onValueChange = [this] { sendMixSettings(); };
        velocitySensitivity.onValueChange = [this] { sendMixSettings(); };
        randomize.onClick = [this] { sendMixSettings(); };
        receiveNoteOff.onClick = [this] { sendMixSettings(); };
        highPassToggle.onClick = [this] { sendFilterSettings(); };
        lowPassToggle.onClick = [this] { sendFilterSettings(); };
        highPassFrequency.onValueChange = [this] { sendFilterSettings(); };
        highPassQ.onValueChange = [this] { sendFilterSettings(); };
        lowPassFrequency.onValueChange = [this] { sendFilterSettings(); };
        lowPassQ.onValueChange = [this] { sendFilterSettings(); };
        for (int index = 0; index < padCount; ++index)
        {
            pads[static_cast<size_t> (index)] = std::make_unique<DrumPad> (
                editor.getProcessor(), midiBaseNote + index,
                [this] (int selected) { selectPad (selected); });
            addAndMakeVisible (*pads[static_cast<size_t> (index)]);
        }
        refresh();
    }

    void refresh() override
    {
        const auto& clusters = editor.getLockedClusters();
        for (int index = 0; index < padCount; ++index)
        {
            auto& pad = *pads[static_cast<size_t> (index)];
            if (index < clusters.size())
            {
                const auto& cluster = clusters.getReference (index);
                const auto name = stringProperty (cluster, "name", "Cluster");
                pad.setButtonText (juce::String (midiBaseNote + index) + "\n" + name);
                pad.setMapped (true);
            }
            else
            {
                pad.setButtonText (juce::String (midiBaseNote + index) + "\nEmpty");
                pad.setMapped (false);
            }
            pad.setActive (editor.getProcessor().getPadState (index) != 0);
        }
        if (clusters.isEmpty())
            filterPadLabel.setText ("Select a populated pad to edit its settings.", juce::dontSendNotification);
        else
        {
            selectedPadIndex = juce::jlimit (0, clusters.size() - 1, selectedPadIndex);
            const auto& selected = clusters.getReference (selectedPadIndex);
            filterPadLabel.setText ("MIDI " + juce::String (midiBaseNote + selectedPadIndex)
                                    + " - " + stringProperty (selected, "name"), juce::dontSendNotification);
        }
        status.setText (editor.getProcessor().isArmed()
                            ? "Sampler armed - MIDI notes 36-" + juce::String (35 + clusters.size())
                            : editor.isBusy() && ! clusters.isEmpty()
                                  ? "Sampler temporarily disarmed while kit data is changing."
                                  : "No locked clusters. Generate and lock sounds, or load a preset.",
                        juce::dontSendNotification);
        savePresetButton.setEnabled (! clusters.isEmpty() && ! editor.isBusy());
        loadPresetButton.setEnabled (! editor.isBusy());
        if (! presetName.hasKeyboardFocus (true)
            && presetName.getText() != editor.getPresetName())
            presetName.setText (editor.getPresetName(), juce::dontSendNotification);
        if (clusters.size() != lastClusterCount)
        {
            lastClusterCount = clusters.size();
            loadSelectedSettings();
        }
        updateFilterControlStates();
    }

    void reloadSelectedSettings()
    {
        const auto& clusters = editor.getLockedClusters();
        selectedPadIndex = clusters.isEmpty() ? 0 : juce::jlimit (0, clusters.size() - 1, selectedPadIndex);
        if (! clusters.isEmpty())
        {
            const auto& selected = clusters.getReference (selectedPadIndex);
            filterPadLabel.setText ("MIDI " + juce::String (midiBaseNote + selectedPadIndex)
                                    + " - " + stringProperty (selected, "name"), juce::dontSendNotification);
            loadSelectedSettings();
        }
        updateFilterControlStates();
    }

    void resized() override
    {
        auto area = getLocalBounds().reduced (30);
        auto statusRow = area.removeFromTop (36);
        auto loadBounds = statusRow.removeFromRight (112);
        loadPresetButton.setBounds (loadBounds.withSizeKeepingCentre (loadBounds.getWidth(), 28));
        statusRow.removeFromRight (6);
        auto saveBounds = statusRow.removeFromRight (112);
        savePresetButton.setBounds (saveBounds.withSizeKeepingCentre (saveBounds.getWidth(), 28));
        statusRow.removeFromRight (8);
        presetName.setBounds (statusRow.removeFromRight (170).withSizeKeepingCentre (170, 28));
        status.setBounds (statusRow);
        area.removeFromTop (8);
        auto filters = area.removeFromRight (280);
        area.removeFromRight (12);
        filterGroup.setBounds (filters);
        auto filterContent = filters.reduced (12, 27);
        filterPadLabel.setBounds (filterContent.removeFromTop (24));
        layoutControlRow (filterContent, volumeLabel, volumeDb);
        layoutControlRow (filterContent, attackLabel, attack);
        layoutControlRow (filterContent, sensitivityLabel, velocitySensitivity);
        randomize.setBounds (filterContent.removeFromTop (22));
        receiveNoteOff.setBounds (filterContent.removeFromTop (22));
        filterContent.removeFromTop (4);
        highPassToggle.setBounds (filterContent.removeFromTop (22));
        layoutFilterRow (filterContent, highPassFrequencyLabel, highPassFrequency);
        layoutFilterRow (filterContent, highPassQLabel, highPassQ);
        filterContent.removeFromTop (4);
        lowPassToggle.setBounds (filterContent.removeFromTop (22));
        layoutFilterRow (filterContent, lowPassFrequencyLabel, lowPassFrequency);
        layoutFilterRow (filterContent, lowPassQLabel, lowPassQ);

        auto grid = area.withSizeKeepingCentre (juce::jmin (area.getWidth(), 580),
                                                juce::jmin (area.getHeight(), 500));
        const auto gap = 12;
        const auto cellW = (grid.getWidth() - gap * 3) / 4;
        const auto cellH = (grid.getHeight() - gap * 3) / 4;
        for (int index = 0; index < padCount; ++index)
        {
            const auto row = 3 - index / 4;
            const auto col = index % 4;
            pads[static_cast<size_t> (index)]->setBounds (
                grid.getX() + col * (cellW + gap), grid.getY() + row * (cellH + gap), cellW, cellH);
        }
    }

private:
    static void setupMixSlider (juce::Slider& slider, double minimum, double maximum,
                                double value, double interval)
    {
        slider.setSliderStyle (juce::Slider::LinearHorizontal);
        slider.setTextBoxStyle (juce::Slider::TextBoxRight, false, 60, 18);
        slider.setRange (minimum, maximum, interval);
        slider.setValue (value, juce::dontSendNotification);
        slider.setColour (juce::Slider::trackColourId, juce::Colour (0xff6db9a9));
        slider.setColour (juce::Slider::thumbColourId, juce::Colour (0xffe5eceb));
    }

    static void setupFilterSlider (juce::Slider& slider, double minimum, double maximum,
                                   double value, bool frequency)
    {
        slider.setSliderStyle (juce::Slider::LinearHorizontal);
        slider.setTextBoxStyle (juce::Slider::TextBoxRight, false, 54, 18);
        slider.setRange (minimum, maximum, frequency ? 1.0 : 0.01);
        if (frequency) slider.setSkewFactorFromMidPoint (1000.0);
        slider.setValue (value, juce::dontSendNotification);
        slider.setColour (juce::Slider::trackColourId, juce::Colour (0xff6db9a9));
        slider.setColour (juce::Slider::thumbColourId, juce::Colour (0xffe5eceb));
    }

    static void layoutFilterRow (juce::Rectangle<int>& area, juce::Label& label, juce::Slider& slider)
    {
        auto row = area.removeFromTop (31);
        label.setBounds (row.removeFromTop (18));
        slider.setBounds (row);
    }

    static void layoutControlRow (juce::Rectangle<int>& area, juce::Label& label, juce::Slider& slider)
    {
        auto row = area.removeFromTop (36);
        label.setBounds (row.removeFromTop (18));
        slider.setBounds (row);
    }

    void selectPad (int index)
    {
        if (index < 0 || index >= editor.getLockedClusters().size()) return;
        selectedPadIndex = index;
        const auto& cluster = editor.getLockedClusters().getReference (index);
        filterPadLabel.setText ("MIDI " + juce::String (midiBaseNote + index)
                                + " - " + stringProperty (cluster, "name"), juce::dontSendNotification);
        loadSelectedSettings();
        updateFilterControlStates();
    }

    void loadSelectedSettings()
    {
        if (selectedPadIndex < 0 || selectedPadIndex >= editor.getLockedClusters().size()) return;
        const auto settings = editor.getProcessor().getPadSettings (midiBaseNote + selectedPadIndex);
        volumeDb.setValue (settings.volumeDb, juce::dontSendNotification);
        attack.setValue (settings.attack * 100.0f, juce::dontSendNotification);
        velocitySensitivity.setValue (settings.velocitySensitivity * 100.0f, juce::dontSendNotification);
        randomize.setToggleState (settings.randomizeHits, juce::dontSendNotification);
        receiveNoteOff.setToggleState (settings.receiveNoteOff, juce::dontSendNotification);
        highPassToggle.setToggleState (settings.highPassEnabled, juce::dontSendNotification);
        highPassFrequency.setValue (settings.highPassFrequency, juce::dontSendNotification);
        highPassQ.setValue (settings.highPassQ, juce::dontSendNotification);
        lowPassToggle.setToggleState (settings.lowPassEnabled, juce::dontSendNotification);
        lowPassFrequency.setValue (settings.lowPassFrequency, juce::dontSendNotification);
        lowPassQ.setValue (settings.lowPassQ, juce::dontSendNotification);
    }

    void sendMixSettings()
    {
        if (selectedPadIndex < 0 || selectedPadIndex >= editor.getLockedClusters().size()) return;
        auto settings = editor.getProcessor().getPadSettings (midiBaseNote + selectedPadIndex);
        settings.volumeDb = static_cast<float> (volumeDb.getValue());
        settings.attack = static_cast<float> (attack.getValue() / 100.0);
        settings.velocitySensitivity = static_cast<float> (velocitySensitivity.getValue() / 100.0);
        settings.randomizeHits = randomize.getToggleState();
        settings.receiveNoteOff = receiveNoteOff.getToggleState();
        editor.getProcessor().setPadSettings (midiBaseNote + selectedPadIndex, settings);
    }

    void sendFilterSettings()
    {
        if (selectedPadIndex < 0 || selectedPadIndex >= editor.getLockedClusters().size()) return;
        auto settings = editor.getProcessor().getPadSettings (midiBaseNote + selectedPadIndex);
        settings.highPassEnabled = highPassToggle.getToggleState();
        settings.highPassFrequency = static_cast<float> (highPassFrequency.getValue());
        settings.highPassQ = static_cast<float> (highPassQ.getValue());
        settings.lowPassEnabled = lowPassToggle.getToggleState();
        settings.lowPassFrequency = static_cast<float> (lowPassFrequency.getValue());
        settings.lowPassQ = static_cast<float> (lowPassQ.getValue());
        editor.getProcessor().setPadSettings (midiBaseNote + selectedPadIndex, settings);
        updateFilterControlStates();
    }

    void updateFilterControlStates()
    {
        const auto mapped = selectedPadIndex >= 0 && selectedPadIndex < editor.getLockedClusters().size();
        volumeDb.setEnabled (mapped);
        attack.setEnabled (mapped);
        velocitySensitivity.setEnabled (mapped);
        randomize.setEnabled (mapped);
        receiveNoteOff.setEnabled (mapped);
        highPassToggle.setEnabled (mapped);
        highPassFrequency.setEnabled (mapped && highPassToggle.getToggleState());
        highPassQ.setEnabled (mapped && highPassToggle.getToggleState());
        lowPassToggle.setEnabled (mapped);
        lowPassFrequency.setEnabled (mapped && lowPassToggle.getToggleState());
        lowPassQ.setEnabled (mapped && lowPassToggle.getToggleState());
    }

    juce::Label status;
    juce::TextEditor presetName;
    juce::TextButton savePresetButton { "Save preset..." }, loadPresetButton { "Load preset..." };
    juce::GroupComponent filterGroup;
    juce::Label filterPadLabel, volumeLabel, attackLabel, sensitivityLabel;
    juce::Label highPassFrequencyLabel, highPassQLabel, lowPassFrequencyLabel, lowPassQLabel;
    juce::Slider volumeDb, attack, velocitySensitivity;
    juce::ToggleButton randomize, receiveNoteOff, highPassToggle, lowPassToggle;
    juce::Slider highPassFrequency, highPassQ, lowPassFrequency, lowPassQ;
    std::array<std::unique_ptr<DrumPad>, padCount> pads;
    int selectedPadIndex = 0;
    int lastClusterCount = -1;
};

class DrumSamplerAudioProcessorEditor::LockedPage final : public Page
{
public:
    explicit LockedPage (DrumSamplerAudioProcessorEditor& owner)
        : Page (owner), listModel (std::make_unique<ClusterRows>())
    {
        heading.setText ("Current kit pieces - row order sets MIDI notes beginning at 36", juce::dontSendNotification);
        heading.setColour (juce::Label::textColourId, juce::Colour (0xffd5dddd));
        addAndMakeVisible (heading);
        presetName.setTextToShowWhenEmpty ("Kit name", juce::Colour (0xff889795));
        presetName.setText (editor.getPresetName(), juce::dontSendNotification);
        presetName.setTooltip ("Name used when saving this kit in the Drum Shed kits folder");
        styleTextEditor (presetName);
        presetName.onTextChange = [this] { editor.setPresetName (presetName.getText()); };
        addAndMakeVisible (presetName);
        listModel->rowCount = [this] { return editor.getLockedClusters().size(); };
        listModel->rowText = [this] (int row) { return editor.lockedRowText (row); };
        listModel->showPlayButton = true;
        listModel->rowClicked = [this] (int row, int x)
        {
            if (x >= list.getWidth() - 42)
                editor.requestLockedPreview (row);
        };
        listModel->selectionChanged = [this] { updateButtons(); };
        list.setModel (listModel.get());
        list.setRowHeight (38);
        list.setColour (juce::ListBox::backgroundColourId, juce::Colour (0xff242a2c));
        list.setTooltip ("Click a row to select it for actions, or click its play button to audition it.");
        addAndMakeVisible (list);
        addAndMakeVisible (moveUp);
        addAndMakeVisible (moveDown);
        addAndMakeVisible (rename);
        addAndMakeVisible (deleteButton);
        addAndMakeVisible (addToOtherKit);
        addAndMakeVisible (clear);
        addAndMakeVisible (save);
        addAndMakeVisible (load);
        moveUp.onClick = [this] { editor.moveLocked (list.getSelectedRow(), -1); };
        moveDown.onClick = [this] { editor.moveLocked (list.getSelectedRow(), 1); };
        rename.onClick = [this] { editor.renameLocked (list.getSelectedRow()); };
        deleteButton.onClick = [this] { editor.deleteLocked (list.getSelectedRow()); };
        addToOtherKit.onClick = [this] { editor.addSelectedClusterToOtherKit (list.getSelectedRow()); };
        clear.onClick = [this] { editor.clearKit(); };
        save.onClick = [this] { editor.savePreset(); };
        load.onClick = [this] { editor.loadPreset(); };
        refresh();
    }

    void refresh() override
    {
        list.updateContent();
        updateButtons();
    }

    void selectRow (int row)
    {
        if (row >= 0 && row < editor.getLockedClusters().size())
            list.selectRow (row, true, true);
        else
            list.deselectAllRows();
        updateButtons();
    }

    void resized() override
    {
        auto area = getLocalBounds().reduced (18);
        auto header = area.removeFromTop (34);
        auto loadBounds = header.removeFromRight (126);
        load.setBounds (loadBounds);
        header.removeFromRight (6);
        auto saveBounds = header.removeFromRight (112);
        save.setBounds (saveBounds);
        header.removeFromRight (8);
        presetName.setBounds (header.removeFromRight (170));
        heading.setBounds (header);
        area.removeFromTop (6);
        auto actions = area.removeFromBottom (42);
        moveUp.setBounds (actions.removeFromLeft (95)); actions.removeFromLeft (6);
        moveDown.setBounds (actions.removeFromLeft (100)); actions.removeFromLeft (10);
        rename.setBounds (actions.removeFromLeft (110)); actions.removeFromLeft (8);
        deleteButton.setBounds (actions.removeFromLeft (90)); actions.removeFromLeft (8);
        addToOtherKit.setBounds (actions.removeFromLeft (142)); actions.removeFromLeft (8);
        clear.setBounds (actions.removeFromRight (110));
        list.setBounds (area);
    }

private:
    void updateButtons()
    {
        const auto row = list.getSelectedRow();
        const auto hasSelection = row >= 0 && row < editor.getLockedClusters().size();
        moveUp.setEnabled (hasSelection && row > 0 && ! editor.isBusy());
        moveDown.setEnabled (hasSelection && row + 1 < editor.getLockedClusters().size() && ! editor.isBusy());
        rename.setEnabled (hasSelection && ! editor.isBusy());
        deleteButton.setEnabled (hasSelection && ! editor.isBusy());
        addToOtherKit.setEnabled (hasSelection && ! editor.isBusy());
        clear.setEnabled (! editor.getLockedClusters().isEmpty() && ! editor.isBusy());
        save.setEnabled (! editor.getLockedClusters().isEmpty() && ! editor.isBusy());
        load.setEnabled (! editor.isBusy());
        if (! presetName.hasKeyboardFocus (true)
            && presetName.getText() != editor.getPresetName())
            presetName.setText (editor.getPresetName(), juce::dontSendNotification);
    }

    std::unique_ptr<ClusterRows> listModel;
    juce::ListBox list;
    juce::Label heading;
    juce::TextEditor presetName;
    juce::TextButton moveUp { "Move up" }, moveDown { "Move down" }, rename { "Rename" };
    juce::TextButton deleteButton { "Delete" };
    juce::TextButton addToOtherKit { "Add to other kit" };
    juce::TextButton clear { "Clear kit..." };
    juce::TextButton save { "Save preset..." }, load { "Load preset..." };
};

class DrumSamplerAudioProcessorEditor::GenerationPage final : public Page
{
public:
    explicit GenerationPage (DrumSamplerAudioProcessorEditor& owner)
        : Page (owner), listModel (std::make_unique<ClusterRows>()),
          pieceModel (std::make_unique<ClusterRows>())
    {
        setupLabel (styleLabel, "Style words");
        setupLabel (piecesLabel, "Kit pieces");
        setupLabel (barsLabel, "Bars");
        setupLabel (bpmLabel, "BPM");
        setupLabel (seedLabel, "Seed");
        setupLabel (stepsLabel, "Steps");
        setupLabel (hint, "Click rows to select; use play to audition. Up to 4 clusters/piece, 5 hits/cluster (original + soft/loud), noise 0.30.");
        addAndMakeVisible (styleLabel); addAndMakeVisible (style);
        addAndMakeVisible (piecesLabel); addAndMakeVisible (pieceList);
        addAndMakeVisible (pieceEntry); addAndMakeVisible (addPiece); addAndMakeVisible (removePiece);
        addAndMakeVisible (barsLabel); addAndMakeVisible (bars);
        addAndMakeVisible (bpmLabel); addAndMakeVisible (bpm);
        addAndMakeVisible (seedLabel); addAndMakeVisible (seed);
        addAndMakeVisible (stepsLabel); addAndMakeVisible (steps);
        addAndMakeVisible (hint);
        style.setText ("latin"); pieceEntry.setTextToShowWhenEmpty ("e.g. kick drum", juce::Colour (0xff889795));
        kitPieces.add ("conga"); bars.setText ("32");
        bpm.setText ("120"); seed.setText ("1235"); steps.setText ("8");
        for (auto* editor : { &style, &pieceEntry, &bars, &bpm, &seed, &steps }) styleTextEditor (*editor);

        pieceModel->rowCount = [this] { return kitPieces.size(); };
        pieceModel->rowText = [this] (int row) { return row >= 0 && row < kitPieces.size() ? kitPieces[row] : juce::String(); };
        pieceModel->selectionChanged = [this] { updateButtons(); };
        pieceList.setModel (pieceModel.get());
        pieceList.setRowHeight (26);
        pieceList.setColour (juce::ListBox::backgroundColourId, juce::Colour (0xff242a2c));

        addPiece.onClick = [this]
        {
            const auto piece = pieceEntry.getText().trim().toLowerCase();
            if (piece.isEmpty() || kitPieces.contains (piece)) return;
            kitPieces.add (piece);
            pieceEntry.clear();
            pieceList.updateContent();
            updateButtons();
        };
        removePiece.onClick = [this]
        {
            const auto row = pieceList.getSelectedRow();
            if (row < 0 || row >= kitPieces.size()) return;
            kitPieces.remove (row);
            pieceList.updateContent();
            updateButtons();
        };

        listModel->rowCount = [this] { return editor.getPendingClusters().size(); };
        listModel->rowText = [this] (int row) { return editor.pendingRowText (row); };
        listModel->rowIsChecked = [this] (int row) { return editor.isPendingRowSelected (row); };
        listModel->showPlayButton = true;
        listModel->rowClicked = [this] (int row, int x)
        {
            if (x >= list.getWidth() - 42)
                editor.requestPreview (row);
            else
                toggleRowSelection (row);
        };
        listModel->selectionChanged = [this] { updateButtons(); };
        list.setModel (listModel.get());
        list.setRowHeight (38);
        list.setColour (juce::ListBox::backgroundColourId, juce::Colour (0xff242a2c));
        list.setTooltip ("Click a cluster row to toggle selection, or click its play button to audition it.");
        addAndMakeVisible (list);
        addAndMakeVisible (generate);
        addAndMakeVisible (lock); addAndMakeVisible (discard);
        generate.onClick = [this]
        {
            editor.clearPendingSelection();
            editor.requestGenerate (style.getText(), kitPieces.joinIntoString (","), bars.getText().getIntValue(),
                                    bpm.getText().getIntValue(), seed.getText().getIntValue(),
                                    steps.getText().getIntValue());
        };
        lock.onClick = [this] { editor.requestLockSelected (editor.getSelectedPendingRows()); };
        discard.onClick = [this]
        {
            editor.clearPendingSelection();
            editor.discardPending();
        };
        refresh();
    }

    void refresh() override
    {
        const auto pendingCount = editor.getPendingClusters().size();
        if (pendingCount == 0)
            editor.clearPendingSelection();
        list.updateContent();
        updateButtons();
    }

    void resized() override
    {
        auto area = getLocalBounds().reduced (18);
        auto row = area.removeFromTop (38);
        styleLabel.setBounds (row.removeFromLeft (95)); style.setBounds (row);
        piecesLabel.setBounds (area.removeFromTop (25));
        auto pieceArea = area.removeFromTop (76);
        const auto listWidth = juce::jmin (220, pieceArea.getWidth() / 2);
        pieceList.setBounds (pieceArea.removeFromLeft (listWidth));
        pieceArea.removeFromLeft (12);
        pieceEntry.setBounds (pieceArea.removeFromTop (30));
        pieceArea.removeFromTop (5);
        addPiece.setBounds (pieceArea.removeFromLeft (92));
        pieceArea.removeFromLeft (6);
        removePiece.setBounds (pieceArea.removeFromLeft (140));
        row = area.removeFromTop (36);
        const auto fieldW = row.getWidth() / 4;
        layoutField (barsLabel, bars, row.removeFromLeft (fieldW));
        layoutField (bpmLabel, bpm, row.removeFromLeft (fieldW));
        layoutField (seedLabel, seed, row.removeFromLeft (fieldW));
        layoutField (stepsLabel, steps, row);
        hint.setBounds (area.removeFromTop (28));
        area.removeFromTop (5);
        generate.setBounds (area.removeFromTop (38));
        area.removeFromTop (9);
        auto buttons = area.removeFromBottom (40);
        lock.setBounds (buttons.removeFromLeft (165)); buttons.removeFromLeft (8);
        discard.setBounds (buttons.removeFromLeft (155));
        area.removeFromBottom (8);
        list.setBounds (area);
    }

private:
    static void setupLabel (juce::Label& label, const juce::String& text)
    {
        label.setText (text, juce::dontSendNotification);
        label.setColour (juce::Label::textColourId, juce::Colour (0xffd5dddd));
        label.setJustificationType (juce::Justification::centredLeft);
    }

    static void layoutField (juce::Label& label, juce::TextEditor& field, juce::Rectangle<int> area)
    {
        label.setBounds (area.removeFromLeft (50));
        field.setBounds (area.reduced (3, 2));
    }

    void updateButtons()
    {
        const auto hasPending = ! editor.getPendingClusters().isEmpty();
        const auto selected = ! editor.getSelectedPendingRows().isEmpty();
        const auto progressText = editor.statusMessage;
        auto calls = juce::String();
        auto percent = juce::String();
        auto elapsed = juce::String();
        auto eta = juce::String();
        const auto callsEnd = progressText.indexOf (" calls");
        if (callsEnd > 0)
        {
            const auto callPart = progressText.substring (0, callsEnd);
            calls = callPart.substring (callPart.lastIndexOfChar (' ') + 1);
            const auto percentEnd = progressText.indexOfChar ('%');
            if (percentEnd > 0)
                percent = progressText.substring (progressText.substring (0, percentEnd).lastIndexOfChar (' ') + 1,
                                                  percentEnd + 1);
            const auto elapsedStart = progressText.indexOf ("elapsed ");
            if (elapsedStart >= 0)
            {
                const auto start = elapsedStart + 8;
                const auto end = progressText.indexOf (start, " | ");
                elapsed = progressText.substring (start, end < 0 ? progressText.length() : end).trim();
            }
            const auto etaStart = progressText.indexOf ("ETA ");
            if (etaStart >= 0)
            {
                const auto start = etaStart + 4;
                eta = progressText.substring (start).trim();
            }
        }
        auto compact = calls.isNotEmpty() ? calls : progressText;
        if (editor.currentOperation == "lock")
        {
            if (percent.isNotEmpty()) compact += " " + percent;
            if (eta.isNotEmpty()) compact += eta.containsIgnoreCase ("estimating")
                ? " ETA soon" : " ETA " + eta;
            if (compact.length() > 18) compact = compact.substring (0, 15) + "...";
        }
        else
        {
            if (percent.isNotEmpty()) compact += " - " + percent;
            if (elapsed.isNotEmpty()) compact += " - elapsed " + elapsed;
            if (eta.isNotEmpty()) compact += " - ETA " + eta;
            if (compact.length() > 70) compact = compact.substring (0, 67) + "...";
        }
        if (editor.isBusy() && editor.currentOperation == "generate")
            generate.setButtonText ("Generating: " + compact);
        else
            generate.setButtonText ("Generate kit pieces and extract clusters");
        if (editor.isBusy() && editor.currentOperation == "lock")
            lock.setButtonText (compact);
        else
            lock.setButtonText ("Lock selected clusters");
        generate.setTooltip (editor.statusMessage);
        lock.setTooltip (editor.statusMessage);
        generate.setEnabled (! editor.isBusy() && ! hasPending && ! kitPieces.isEmpty());
        addPiece.setEnabled (! editor.isBusy());
        removePiece.setEnabled (! editor.isBusy() && pieceList.getSelectedRow() >= 0 && kitPieces.size() > 0);
        list.setEnabled (! editor.isBusy() && hasPending);
        lock.setEnabled (! editor.isBusy() && selected);
        discard.setEnabled (! editor.isBusy() && hasPending);
    }

    void toggleRowSelection (int row)
    {
        editor.togglePendingRowSelection (row);
        list.repaintRow (row);
        updateButtons();
    }

    std::unique_ptr<ClusterRows> listModel;
    std::unique_ptr<ClusterRows> pieceModel;
    juce::ListBox list;
    juce::ListBox pieceList;
    juce::Label styleLabel, piecesLabel, barsLabel, bpmLabel, seedLabel, stepsLabel, hint;
    juce::TextEditor style, pieceEntry, bars, bpm, seed, steps;
    juce::StringArray kitPieces;
    juce::TextButton addPiece { "Add piece" }, removePiece { "Remove selected" };
    juce::TextButton generate { "Generate kit pieces and extract clusters" };
    juce::TextButton lock { "Lock selected clusters" }, discard { "Discard batch" };
};

DrumSamplerAudioProcessorEditor::DrumSamplerAudioProcessorEditor (DrumSamplerAudioProcessor& owner)
    : AudioProcessorEditor (&owner), samplerProcessor (owner)
{
    const auto storedState = juce::JSON::parse (samplerProcessor.getEditorStateJson());
    const auto storedLocked = getProperty (storedState, "locked_clusters");
    const auto storedPending = getProperty (storedState, "pending_clusters");
    if (storedLocked.isArray()) lockedClusters = *storedLocked.getArray();
    if (storedPending.isArray()) pendingClusters = *storedPending.getArray();
    pendingStyleWords = stringProperty (storedState, "pending_style_words");
    currentPresetName = stringProperty (storedState, "preset_name");
    currentPresetPath = stringProperty (storedState, "preset_path");
    const auto storedSeed = getProperty (storedState, "pending_seed");
    const auto storedSteps = getProperty (storedState, "pending_steps");
    if (! storedSeed.isVoid()) pendingSeed = storedSeed.toString().getIntValue();
    if (! storedSteps.isVoid()) pendingSteps = storedSteps.toString().getIntValue();
    const auto storedBusy = getProperty (storedState, "busy");
    busy = ! storedBusy.isVoid() && storedBusy.toString().getIntValue() != 0;
    currentOperation = stringProperty (storedState, "current_operation");
    const auto storedArmed = getProperty (storedState, "sampler_was_armed");
    samplerWasArmed = ! storedArmed.isVoid() && storedArmed.toString().getIntValue() != 0;
    const auto storedClearAfterSave = getProperty (storedState, "clear_after_preset_save");
    clearAfterPresetSave = ! storedClearAfterSave.isVoid()
                        && storedClearAfterSave.toString().getIntValue() != 0;
    const auto selectedRows = getProperty (storedState, "selected_pending_rows");
    if (selectedRows.isArray())
        for (const auto& row : *selectedRows.getArray())
        {
            const auto index = row.toString().getIntValue();
            if (index >= 0 && index < pendingClusters.size())
                selectedPendingRows.addRange (juce::Range<int> (index, index + 1));
        }
    if (busy)
        statusMessage = currentOperation == "generate" ? "Generation is running in the background."
                      : currentOperation == "lock" ? "Kit-piece expressions are being prepared in the background."
                      : currentOperation == "preset_save" ? "Saving the sampler preset in the background."
                      : "Loading the sampler preset in the background.";
    else if (! pendingClusters.isEmpty())
        statusMessage = "Restored " + juce::String (pendingClusters.size())
                      + " prospective clusters. Choose pieces to audition or lock.";
    else if (! lockedClusters.isEmpty())
        statusMessage = "Restored kit with " + juce::String (lockedClusters.size()) + " locked pieces.";

    setSize (960, 680);
    setResizable (true, true);
    setResizeLimits (760, 640, 1400, 1100);
    titleLabel.setText ("Drum Shed", juce::dontSendNotification);
    titleLabel.setColour (juce::Label::textColourId, juce::Colour (0xffe5eceb));
    titleLabel.setFont (juce::Font (juce::FontOptions (18.0f, juce::Font::bold)));
    addAndMakeVisible (titleLabel);
    globalStatus.setColour (juce::Label::textColourId, juce::Colour (0xffaab9b6));
    globalStatus.setText (statusMessage, juce::dontSendNotification);
    globalStatus.setJustificationType (juce::Justification::centredLeft);
    addAndMakeVisible (globalStatus);
    addAndMakeVisible (consoleToggle);
    consoleToggle.onClick = [this]
    {
        showConsole = ! showConsole;
        console.setVisible (showConsole);
        consoleToggle.setButtonText (showConsole ? "Hide Console" : "Show Console");
        setSize (showConsole ? 1260 : 960, 680);
    };
    console.setMultiLine (true);
    console.setReadOnly (true);
    console.setScrollbarsShown (true);
    console.setCaretVisible (false);
    console.setColour (juce::TextEditor::backgroundColourId, juce::Colour (0xff171b1c));
    console.setColour (juce::TextEditor::textColourId, juce::Colour (0xffb7c5c2));
    console.setVisible (false);
    addAndMakeVisible (console);

    samplerPage = new SamplerPage (*this);
    lockedPage = new LockedPage (*this);
    generationPage = new GenerationPage (*this);
    tabs.addTab ("Play", juce::Colour (0xff293235), samplerPage, true);
    tabs.addTab ("Manage Current Kit Pieces", juce::Colour (0xff293235), lockedPage, true);
    tabs.addTab ("Generate", juce::Colour (0xff293235), generationPage, true);
    addAndMakeVisible (tabs);
    refreshPages();
    startTimerHz (30);
    consumeWorkerOutput();
    if (busy && ! samplerProcessor.isBackendProcessRunning() && ! backendResultReceived)
    {
        const auto clearWasPending = clearAfterPresetSave;
        clearAfterPresetSave = false;
        statusMessage = clearWasPending
            ? "Preset save was interrupted; kit was not cleared."
            : "The previous backend operation was interrupted before it returned a result.";
        samplerProcessor.setArmed (samplerWasArmed);
        setBusy (false, statusMessage);
    }
}

DrumSamplerAudioProcessorEditor::~DrumSamplerAudioProcessorEditor()
{
    stopTimer();
    storeEditorState();
    if (busy && samplerWasArmed)
        samplerProcessor.setArmed (true);
}

void DrumSamplerAudioProcessorEditor::paint (juce::Graphics& graphics)
{
    graphics.fillAll (juce::Colour (0xff1d2224));
}

void DrumSamplerAudioProcessorEditor::resized()
{
    auto area = getLocalBounds().reduced (12);
    auto top = area.removeFromTop (36);
    titleLabel.setBounds (top.removeFromLeft (450));
    consoleToggle.setBounds (top.removeFromRight (125));
    globalStatus.setBounds (area.removeFromTop (27));
    area.removeFromTop (5);
    if (showConsole)
    {
        auto consoleColumn = area.removeFromRight (area.getWidth() / 3);
        area.removeFromRight (10);
        console.setBounds (consoleColumn);
    }
    else
        console.setBounds (juce::Rectangle<int>());
    tabs.setBounds (area);
}

juce::var DrumSamplerAudioProcessorEditor::makeObject()
{
    return juce::var (new juce::DynamicObject());
}

juce::var DrumSamplerAudioProcessorEditor::getProperty (const juce::var& object,
                                                        const juce::Identifier& name)
{
    return property (object, name);
}

juce::String DrumSamplerAudioProcessorEditor::pendingRowText (int row) const
{
    if (row < 0 || row >= pendingClusters.size()) return {};
    const auto& cluster = pendingClusters.getReference (row);
    return "New kit element " + juce::String (row + 1)
        + " - " + stringProperty (cluster, "hit_count") + " hits - "
        + stringProperty (cluster, "expression_hit_count") + " expression samples";
}

juce::String DrumSamplerAudioProcessorEditor::lockedRowText (int row) const
{
    if (row < 0 || row >= lockedClusters.size()) return {};
    const auto& cluster = lockedClusters.getReference (row);
    const auto bank = property (cluster, "bank");
    const auto count = bank.isArray() ? bank.getArray()->size() : 0;
    return juce::String (midiBaseNote + row) + "  -  " + stringProperty (cluster, "name")
        + "  -  " + stringProperty (cluster, "piece") + "  -  "
        + stringProperty (cluster, "source_cluster_id") + "  -  " + juce::String (count) + " hits";
}

void DrumSamplerAudioProcessorEditor::requestGenerate (const juce::String& style,
                                                        const juce::String& piecesText,
                                                        int bars, int bpm, int seed, int steps)
{
    if (busy || ! pendingClusters.isEmpty()) return;
    juce::StringArray pieces;
    pieces.addTokens (piecesText, ",", "\"'");
    pieces.trim();
    pieces.removeEmptyStrings();
    if (style.trim().isEmpty() || pieces.isEmpty() || bars < 1 || bpm < 1 || steps < 1)
    {
        appendConsole ("Enter style words, at least one kit piece, and positive bars/BPM/steps.");
        statusMessage = "Check the generation fields; style, kit pieces, bars, BPM, and steps are required.";
        refreshPages();
        return;
    }
    juce::Array<juce::var> pieceValues;
    for (const auto& piece : pieces)
        pieceValues.add (piece.trim());
    pendingStyleWords = style.trim();
    pendingSeed = seed;
    pendingSteps = steps;
    launchBackend (objectWith ({ { "operation", "generate" }, { "style_words", style.trim() },
                                 { "kit_pieces", juce::var (pieceValues) }, { "bars", bars },
                                 { "bpm", bpm }, { "seed", seed }, { "steps", steps } }),
                   "generate", false);
}

void DrumSamplerAudioProcessorEditor::requestLockSelected (const juce::SparseSet<int>& rows)
{
    if (busy || rows.isEmpty()) return;
    juce::Array<juce::var> selected;
    for (int index = 0; index < rows.size(); ++index)
    {
        const auto row = rows[index];
        if (row >= 0 && row < pendingClusters.size()) selected.add (pendingClusters.getReference (row));
    }
    if (selected.isEmpty()) return;
    if (lockedClusters.size() + selected.size() > 128 - midiBaseNote)
    {
        statusMessage = "MIDI notes starting at 36 can map at most 92 locked clusters.";
        appendConsole (statusMessage);
        refreshPages();
        return;
    }
    launchBackend (objectWith ({ { "operation", "lock" }, { "clusters", juce::var (selected) },
                                 { "style_words", pendingStyleWords },
                                 { "seed", pendingSeed }, { "steps", pendingSteps } }), "lock", true);
}

void DrumSamplerAudioProcessorEditor::requestPreview (int row)
{
    if (busy || row < 0 || row >= pendingClusters.size()) return;
    const auto& cluster = pendingClusters.getReference (row);
    const auto runDir = juce::File (stringProperty (cluster, "run_dir"));
    const auto hitRows = getProperty (cluster, "hit_rows");
    if (! hitRows.isArray()) return;
    std::vector<DrumHit> hits;
    juce::String error;
    for (int index = 0; index < juce::jmin (5, hitRows.getArray()->size()); ++index)
    {
        const auto& hitRow = hitRows.getArray()->getReference (index);
        const auto file = runDir.getChildFile (stringProperty (hitRow, "file"));
        DrumHit hit;
        if (! readAudio (file, hit.original, error))
        {
            appendConsole (error);
            return;
        }
        hit.soft = hit.original;
        hit.loud = hit.original;
        hit.memberIndex = property (hitRow, "member_index").toString().getIntValue();
        hit.sourceHitIndex = property (hitRow, "source_hit_index").toString().getIntValue();
        hits.push_back (std::move (hit));
    }
    samplerProcessor.setPreviewHits (std::move (hits));
    statusMessage = "Auditioning " + stringProperty (cluster, "cluster_id") + " using its representative hits.";
    refreshPages();
}

void DrumSamplerAudioProcessorEditor::requestLockedPreview (int row)
{
    if (busy || row < 0 || row >= lockedClusters.size()) return;

    const auto& cluster = lockedClusters.getReference (row);
    const auto bank = property (cluster, "bank");
    if (! bank.isArray() || bank.getArray()->isEmpty())
    {
        appendConsole ("Cluster " + stringProperty (cluster, "name") + " contains no audio hits.");
        return;
    }

    std::vector<DrumHit> hits;
    juce::String error;
    for (int index = 0; index < juce::jmin (5, bank.getArray()->size()); ++index)
    {
        const auto& bankHit = bank.getArray()->getReference (index);
        const auto paths = property (bankHit, "audio_paths");
        const auto originalPath = stringProperty (paths, "original");
        DrumHit hit;
        if (originalPath.isEmpty() || ! readAudio (juce::File (originalPath), hit.original, error))
        {
            appendConsole (error.isEmpty() ? "No original audio is available for the selected kit piece." : error);
            return;
        }
        hit.soft = hit.original;
        hit.loud = hit.original;
        hit.memberIndex = property (bankHit, "member_index").toString().getIntValue();
        hit.sourceHitIndex = property (bankHit, "source_hit_index").toString().getIntValue();
        hits.push_back (std::move (hit));
    }

    samplerProcessor.setPreviewHits (std::move (hits));
    statusMessage = "Auditioning " + stringProperty (cluster, "name") + " using its original hits.";
    refreshPages();
}

void DrumSamplerAudioProcessorEditor::discardPending()
{
    if (busy) return;
    pendingClusters.clear();
    selectedPendingRows.clear();
    pendingStyleWords.clear();
    statusMessage = "Pending batch discarded. Locked clusters are unchanged.";
    appendConsole (statusMessage);
    refreshPages();
}

void DrumSamplerAudioProcessorEditor::renameLocked (int row)
{
    if (busy || row < 0 || row >= lockedClusters.size()) return;
    activeAlert = std::make_unique<juce::AlertWindow> (
        "Rename cluster", "Name shown on its pad:", juce::AlertWindow::NoIcon);
    activeAlert->addTextEditor ("name", stringProperty (lockedClusters.getReference (row), "name"));
    activeAlert->addButton ("Rename", 1, juce::KeyPress (juce::KeyPress::returnKey));
    activeAlert->addButton ("Cancel", 0, juce::KeyPress (juce::KeyPress::escapeKey));
    juce::Component::SafePointer<DrumSamplerAudioProcessorEditor> safeThis (this);
    activeAlert->enterModalState (true, juce::ModalCallbackFunction::create (
        [safeThis, row] (int result)
        {
            if (safeThis == nullptr || safeThis->activeAlert == nullptr) return;
            const auto name = safeThis->activeAlert->getTextEditorContents ("name").trim();
            safeThis->activeAlert.reset();
            if (result == 1 && name.isNotEmpty() && row < safeThis->lockedClusters.size())
            {
                safeThis->lockedClusters.getReference (row).getDynamicObject()->setProperty ("name", name);
                safeThis->statusMessage = "Renamed cluster to " + name + ".";
                safeThis->refreshPages();
            }
        }), false);
}

void DrumSamplerAudioProcessorEditor::moveLocked (int row, int direction)
{
    const auto next = row + direction;
    if (busy || row < 0 || row >= lockedClusters.size() || next < 0 || next >= lockedClusters.size()) return;
    samplerProcessor.setArmed (false);
    auto reordered = lockedClusters;
    std::swap (reordered.getReference (row), reordered.getReference (next));
    std::vector<DrumCluster> runtime;
    juce::String error;
    if (! buildProcessorClusters (reordered, runtime, error))
    {
        appendConsole (error);
        samplerProcessor.setArmed (! lockedClusters.isEmpty());
        return;
    }
    lockedClusters = std::move (reordered);
    samplerProcessor.replaceLockedClusters (std::move (runtime));
    statusMessage = "Moved cluster to MIDI note " + juce::String (midiBaseNote + next) + ".";
    refreshPages();
    if (lockedPage != nullptr) lockedPage->selectRow (next);
}

void DrumSamplerAudioProcessorEditor::deleteLocked (int row)
{
    if (busy || row < 0 || row >= lockedClusters.size()) return;
    const auto name = stringProperty (lockedClusters.getReference (row), "name", "this kit piece");
    juce::Component::SafePointer<DrumSamplerAudioProcessorEditor> safeThis (this);
    juce::AlertWindow::showOkCancelBox (
        juce::AlertWindow::WarningIcon, "Delete kit piece?",
        "Delete '" + name + "' from the current kit?",
        "Delete", "Cancel", this,
        juce::ModalCallbackFunction::create ([safeThis, row, name] (int result)
        {
            if (safeThis == nullptr || result != 1 || safeThis->busy
                || row < 0 || row >= safeThis->lockedClusters.size()) return;

            safeThis->samplerProcessor.setArmed (false);
            auto remaining = safeThis->lockedClusters;
            remaining.remove (row);
            std::vector<DrumCluster> runtime;
            juce::String error;
            if (! safeThis->buildProcessorClusters (remaining, runtime, error))
            {
                safeThis->appendConsole (error);
                safeThis->statusMessage = "Could not delete kit piece: " + error;
                safeThis->samplerProcessor.setArmed (! safeThis->lockedClusters.isEmpty());
                safeThis->refreshPages();
                return;
            }

            safeThis->lockedClusters = std::move (remaining);
            safeThis->samplerProcessor.replaceLockedClusters (std::move (runtime));
            safeThis->statusMessage = "Deleted '" + name + "' from the current kit.";
            safeThis->refreshPages();
            if (safeThis->lockedPage != nullptr)
                safeThis->lockedPage->selectRow (juce::jmin (row, safeThis->lockedClusters.size() - 1));
        }));
}

void DrumSamplerAudioProcessorEditor::addSelectedClusterToOtherKit (int row)
{
    if (busy || row < 0 || row >= lockedClusters.size()) return;
    showPresetBrowser (row);
}

void DrumSamplerAudioProcessorEditor::clearKit()
{
    if (busy || lockedClusters.isEmpty()) return;

    juce::Component::SafePointer<DrumSamplerAudioProcessorEditor> safeThis (this);
    juce::AlertWindow::showYesNoCancelBox (
        juce::AlertWindow::WarningIcon, "Clear current kit?",
        "Would you like to save the current kit before clearing it? Choosing No clears it without saving.",
        "Save then clear", "Clear without saving", "Cancel", this,
        juce::ModalCallbackFunction::create ([safeThis] (int result)
        {
            if (safeThis == nullptr) return;
            if (result == 1)
            {
                safeThis->clearAfterPresetSave = true;
                safeThis->savePreset();
            }
            else if (result == 2)
            {
                safeThis->clearKitNow();
            }
        }));
}

void DrumSamplerAudioProcessorEditor::clearKitNow()
{
    clearAfterPresetSave = false;
    lockedClusters.clear();
    pendingClusters.clear();
    selectedPendingRows.clear();
    pendingStyleWords.clear();
    currentPresetPath.clear();
    samplerProcessor.replaceLockedClusters ({});
    samplerProcessor.resetPadSettings();
    statusMessage = "Kit cleared. The sampler is reset to an empty preset.";
    appendConsole (statusMessage);
    refreshPages();
    if (lockedPage != nullptr) lockedPage->selectRow (-1);
    if (samplerPage != nullptr) samplerPage->reloadSelectedSettings();
}

void DrumSamplerAudioProcessorEditor::savePreset()
{
    if (busy || lockedClusters.isEmpty()) return;
    const auto requestedName = currentPresetName.trim();
    if (requestedName.isEmpty())
    {
        juce::AlertWindow::showMessageBoxAsync (
            juce::AlertWindow::WarningIcon, "Name this kit", "Enter a kit name before saving.", "OK", this);
        if (clearAfterPresetSave)
        {
            clearAfterPresetSave = false;
            statusMessage = "Kit was not cleared because the preset has no name.";
            refreshPages();
        }
        return;
    }

    const auto legalName = juce::File::createLegalFileName (requestedName).trim();
    if (legalName.isEmpty()) return;
    currentPresetName = legalName;
    storeEditorState();
    const auto folder = drumShedPresetDirectory();
    if (! folder.createDirectory().wasOk())
    {
        juce::AlertWindow::showMessageBoxAsync (
            juce::AlertWindow::WarningIcon, "Could not save kit",
            "The Drum Shed kits folder could not be created.", "OK", this);
        clearAfterPresetSave = false;
        return;
    }

    const auto file = folder.getChildFile (legalName + ".zip");
    if (! file.existsAsFile())
    {
        savePresetToFile (file);
        return;
    }

    juce::Component::SafePointer<DrumSamplerAudioProcessorEditor> safeThis (this);
    juce::AlertWindow::showOkCancelBox (
        juce::AlertWindow::WarningIcon, "Replace saved kit?",
        "A kit named '" + legalName + "' already exists. Replace it?",
        "Overwrite", "Cancel", this,
        juce::ModalCallbackFunction::create ([safeThis, file] (int result)
        {
            if (safeThis == nullptr) return;
            if (result == 1)
                safeThis->savePresetToFile (file);
            else if (safeThis->clearAfterPresetSave)
            {
                safeThis->clearAfterPresetSave = false;
                safeThis->statusMessage = "Kit was not cleared because saving was cancelled.";
                safeThis->refreshPages();
            }
        }));
}

void DrumSamplerAudioProcessorEditor::savePresetToFile (const juce::File& file)
{
    if (busy || lockedClusters.isEmpty()) return;
    juce::Array<juce::var> clustersWithSettings;
    for (int index = 0; index < lockedClusters.size(); ++index)
        clustersWithSettings.add (clusterWithCurrentPadSettings (index));
    launchBackend (objectWith ({ { "operation", "preset_save" },
                                 { "clusters", juce::var (clustersWithSettings) },
                                 { "path", file.getFullPathName() } }),
                   "preset_save", true);
}

juce::var DrumSamplerAudioProcessorEditor::clusterWithCurrentPadSettings (int index) const
{
    if (index < 0 || index >= lockedClusters.size()) return {};
    auto cluster = lockedClusters.getReference (index);
    if (cluster.getDynamicObject() == nullptr) return {};
    const auto settings = samplerProcessor.getPadSettings (midiBaseNote + index);
    cluster.getDynamicObject()->setProperty ("pad_settings", objectWith ({
        { "volume_db", settings.volumeDb }, { "attack", settings.attack },
        { "velocity_sensitivity", settings.velocitySensitivity },
        { "randomize_hits", settings.randomizeHits },
        { "receive_note_off", settings.receiveNoteOff },
        { "high_pass_enabled", settings.highPassEnabled },
        { "high_pass_frequency", settings.highPassFrequency },
        { "high_pass_q", settings.highPassQ },
        { "low_pass_enabled", settings.lowPassEnabled },
        { "low_pass_frequency", settings.lowPassFrequency },
        { "low_pass_q", settings.lowPassQ }
    }));
    return cluster;
}

void DrumSamplerAudioProcessorEditor::appendClusterToPreset (int clusterIndex, const juce::File& file)
{
    if (busy || clusterIndex < 0 || clusterIndex >= lockedClusters.size() || ! file.existsAsFile()) return;
    launchBackend (objectWith ({ { "operation", "preset_append_cluster" },
                                 { "path", file.getFullPathName() },
                                 { "cluster", clusterWithCurrentPadSettings (clusterIndex) } }),
                   "preset_append_cluster", true);
}

void DrumSamplerAudioProcessorEditor::loadPreset()
{
    if (busy) return;
    if (! lockedClusters.isEmpty())
    {
        juce::Component::SafePointer<DrumSamplerAudioProcessorEditor> safeThis (this);
        juce::AlertWindow::showOkCancelBox (
            juce::AlertWindow::WarningIcon, "Replace locked kit?",
            "Loading a preset replaces the current locked kit.", "Choose kit", "Cancel", this,
            juce::ModalCallbackFunction::create ([safeThis] (int result)
            {
                if (safeThis != nullptr && result == 1) safeThis->showPresetBrowser();
            }));
        return;
    }
    showPresetBrowser();
}

void DrumSamplerAudioProcessorEditor::showPresetBrowser (int clusterToAppend)
{
    const auto folder = drumShedPresetDirectory();
    juce::Array<juce::File> foundFiles;
    if (folder.isDirectory())
        folder.findChildFiles (foundFiles, juce::File::findFiles, false, "*.zip");

    std::vector<juce::File> files;
    files.reserve (static_cast<size_t> (foundFiles.size()));
    for (const auto& file : foundFiles)
    {
        if (clusterToAppend >= 0 && currentPresetPath.isNotEmpty()
            && file.getFullPathName() == currentPresetPath)
            continue;
        files.push_back (file);
    }
    std::sort (files.begin(), files.end(), [] (const juce::File& left, const juce::File& right)
    {
        return left.getFileName().compareIgnoreCase (right.getFileName()) < 0;
    });
    if (files.empty())
    {
        juce::AlertWindow::showMessageBoxAsync (
            juce::AlertWindow::NoIcon,
            clusterToAppend < 0 ? "No saved kits" : "No other saved kits",
            clusterToAppend < 0 ? "No saved kits were found in the Drum Shed kits folder."
                                : "No other saved kits were found in the Drum Shed kits folder.",
            "OK", this);
        return;
    }

    juce::StringArray names;
    for (const auto& file : files) names.add (file.getFileNameWithoutExtension());
    activeAlert = std::make_unique<juce::AlertWindow> (
        clusterToAppend < 0 ? "Load a saved kit" : "Add to another kit",
        clusterToAppend < 0 ? "Choose a kit to load:" : "Choose the target kit:",
        juce::AlertWindow::NoIcon);
    activeAlert->addComboBox ("preset", names, "Saved kits");
    if (auto* combo = activeAlert->getComboBoxComponent ("preset")) combo->setSelectedId (1);
    activeAlert->addButton (clusterToAppend < 0 ? "Load" : "Add piece", 1,
                            juce::KeyPress (juce::KeyPress::returnKey));
    activeAlert->addButton ("Cancel", 0, juce::KeyPress (juce::KeyPress::escapeKey));
    juce::Component::SafePointer<DrumSamplerAudioProcessorEditor> safeThis (this);
    activeAlert->enterModalState (true, juce::ModalCallbackFunction::create (
        [safeThis, files, clusterToAppend] (int result)
        {
            if (safeThis == nullptr || safeThis->activeAlert == nullptr) return;
            juce::File selectedFile;
            auto* combo = safeThis->activeAlert->getComboBoxComponent ("preset");
            if (result == 1 && combo != nullptr)
            {
                const auto selectedIndex = combo->getSelectedId() - 1;
                if (selectedIndex >= 0 && selectedIndex < static_cast<int> (files.size()))
                    selectedFile = files[static_cast<size_t> (selectedIndex)];
            }

            safeThis->activeAlert.reset();
            if (selectedFile.existsAsFile())
            {
                if (clusterToAppend >= 0)
                    safeThis->appendClusterToPreset (clusterToAppend, selectedFile);
                else
                    safeThis->launchBackend (objectWith ({ { "operation", "preset_load" },
                                                           { "path", selectedFile.getFullPathName() } }),
                                             "preset_load", true);
            }
        }));
}

void DrumSamplerAudioProcessorEditor::launchBackend (juce::var request,
                                                      const juce::String& operation,
                                                      bool suspendSampler)
{
    if (busy) return;
    samplerWasArmed = samplerProcessor.isArmed();
    if (suspendSampler) samplerProcessor.setArmed (false);
    currentOperation = operation;
    backendResultReceived = false;
    setBusy (true, operation == "generate" ? "Generating requested kit-piece loops and extracting clusters..."
                  : operation == "lock" ? "Generating soft and loud expressions for the selected clusters..."
                  : operation == "preset_save" ? "Saving sampler preset..."
                  : operation == "preset_append_cluster" ? "Adding the kit piece to the selected kit..."
                  : "Loading sampler preset...");

    const auto tempDir = juce::File::getSpecialLocation (juce::File::tempDirectory);
    const auto requestFile = tempDir.getNonexistentChildFile ("drum_sampler_request", ".json", false);
    if (! requestFile.replaceWithText (juce::JSON::toString (request, true)))
    {
        appendConsole ("Could not write backend request file.");
        const auto clearWasPending = clearAfterPresetSave;
        clearAfterPresetSave = false;
        setBusy (false, clearWasPending
            ? "Preset save could not start; kit was not cleared."
            : "Could not start the Python backend.");
        samplerProcessor.setArmed (samplerWasArmed);
        return;
    }
    juce::StringArray args;
    args.add (DRUM_SAMPLER_PYTHON_PATH);
    args.add ("-u");
    args.add (DRUM_SAMPLER_BACKEND_PATH);
    args.add ("--request");
    args.add (requestFile.getFullPathName());
    if (! samplerProcessor.startBackendProcess (args, requestFile))
    {
        appendConsole ("Could not launch the Python backend. Check the paths in the build instructions.");
        const auto clearWasPending = clearAfterPresetSave;
        clearAfterPresetSave = false;
        setBusy (false, clearWasPending
            ? "Preset save could not start; kit was not cleared."
            : "Could not launch the Python backend.");
        samplerProcessor.setArmed (samplerWasArmed);
        if (requestFile.existsAsFile()) requestFile.deleteFile();
        return;
    }
    appendConsole ("Started Python backend operation: " + operation);
}

void DrumSamplerAudioProcessorEditor::consumeWorkerOutput()
{
    for (const auto& line : samplerProcessor.collectBackendMessages())
        handleBackendMessage (line);
}

void DrumSamplerAudioProcessorEditor::handleBackendMessage (const juce::String& line)
{
    const auto message = juce::JSON::parse (line);
    if (! message.isObject())
    {
        appendConsole (line);
        return;
    }
    const auto type = stringProperty (message, "type");
    if (type == "log")
    {
        const auto text = stringProperty (message, "message");
        appendConsole (text);
        statusMessage = text;
        refreshPages();
        return;
    }
    if (type == "error")
    {
        backendResultReceived = true;
        const auto error = stringProperty (message, "message", "Unknown backend error");
        appendConsole (error);
        const auto clearWasPending = clearAfterPresetSave;
        clearAfterPresetSave = false;
        statusMessage = clearWasPending
            ? "Preset save failed; kit was not cleared. See the console output."
            : "Operation failed. See the console output.";
        samplerProcessor.setArmed (samplerWasArmed);
        setBusy (false, statusMessage);
        return;
    }
    if (type != "result") return;

    backendResultReceived = true;
    const auto operation = stringProperty (message, "operation");
    const auto payload = getProperty (message, "payload");
    if (operation == "generate")
    {
        const auto clusters = getProperty (payload, "clusters");
        pendingClusters.clear();
        selectedPendingRows.clear();
        if (clusters.isArray())
        {
            pendingClusters = *clusters.getArray();
            for (auto& cluster : pendingClusters)
                if (cluster.getDynamicObject() != nullptr)
                    cluster.getDynamicObject()->setProperty ("style_words", pendingStyleWords);
        }
        statusMessage = "Batch ready: audition the available clusters and lock in the ones to keep.";
        appendConsole ("Extracted " + juce::String (pendingClusters.size()) + " available clusters.");
    }
    else if (operation == "lock")
    {
        const auto newClusters = getProperty (payload, "clusters");
        auto combined = lockedClusters;
        if (newClusters.isArray())
        {
            for (const auto& sourceCluster : *newClusters.getArray())
            {
                auto cluster = sourceCluster;
                if (cluster.getDynamicObject() != nullptr)
                    cluster.getDynamicObject()->setProperty (
                        "name", "New kit element " + juce::String (combined.size() + 1));
                combined.add (cluster);
            }
        }
        std::vector<DrumCluster> runtime;
        juce::String error;
        if (! buildProcessorClusters (combined, runtime, error))
        {
            appendConsole (error);
            statusMessage = "Expression generation finished, but its WAV files could not be loaded.";
            samplerProcessor.setArmed (samplerWasArmed);
        }
        else
        {
            lockedClusters = std::move (combined);
            samplerProcessor.replaceLockedClusters (std::move (runtime));
            pendingClusters.clear();
            selectedPendingRows.clear();
            pendingStyleWords.clear();
            statusMessage = "Locked the selection. The sampler is armed with "
                          + juce::String (lockedClusters.size()) + " clusters.";
            appendConsole ("Locked " + juce::String (newClusters.isArray() ? newClusters.getArray()->size() : 0)
                           + " selected clusters; cumulative kit has " + juce::String (lockedClusters.size()) + ".");
        }
    }
    else if (operation == "preset_save")
    {
        const auto shouldClear = clearAfterPresetSave;
        clearAfterPresetSave = false;
        if (shouldClear)
        {
            statusMessage = "Sampler preset saved: " + stringProperty (payload, "path");
            appendConsole (statusMessage);
            samplerProcessor.setArmed (samplerWasArmed);
            clearKitNow();
        }
        else
        {
            statusMessage = "Sampler preset saved: " + stringProperty (payload, "path");
            currentPresetPath = stringProperty (payload, "path");
            appendConsole (statusMessage);
            samplerProcessor.setArmed (samplerWasArmed);
        }
    }
    else if (operation == "preset_append_cluster")
    {
        const auto targetPath = juce::File (stringProperty (payload, "path"));
        const auto pieceName = stringProperty (payload, "cluster_name", "kit piece");
        const auto midiNote = property (payload, "midi_note").toString().getIntValue();
        statusMessage = "Added '" + pieceName + "' to " + targetPath.getFileNameWithoutExtension()
                      + " at MIDI note " + juce::String (midiNote) + ".";
        appendConsole (statusMessage);
        samplerProcessor.setArmed (samplerWasArmed);
    }
    else if (operation == "preset_load")
    {
        const auto clusters = getProperty (payload, "clusters");
        if (clusters.isArray())
        {
            std::vector<DrumCluster> runtime;
            juce::String error;
            if (! buildProcessorClusters (*clusters.getArray(), runtime, error))
            {
                appendConsole (error);
                statusMessage = "Preset could not be loaded into the sampler.";
                samplerProcessor.setArmed (samplerWasArmed);
            }
            else
            {
                lockedClusters = *clusters.getArray();
                pendingClusters.clear();
                selectedPendingRows.clear();
                pendingStyleWords.clear();
                samplerProcessor.resetPadSettings();
                for (int index = 0; index < lockedClusters.size(); ++index)
                {
                    const auto saved = getProperty (lockedClusters.getReference (index), "pad_settings");
                    if (! saved.isObject()) continue;
                    DrumPadSettings settings;
                    const auto volumeDb = property (saved, "volume_db");
                    const auto legacyVolume = property (saved, "volume");
                    const auto attack = property (saved, "attack");
                    const auto sensitivity = property (saved, "velocity_sensitivity");
                    const auto randomize = property (saved, "randomize_hits");
                    const auto receiveNoteOff = property (saved, "receive_note_off");
                    const auto highPassEnabled = property (saved, "high_pass_enabled");
                    const auto highPassFrequency = property (saved, "high_pass_frequency");
                    const auto highPassQ = property (saved, "high_pass_q");
                    const auto lowPassEnabled = property (saved, "low_pass_enabled");
                    const auto lowPassFrequency = property (saved, "low_pass_frequency");
                    const auto lowPassQ = property (saved, "low_pass_q");
                    if (! volumeDb.isVoid())
                        settings.volumeDb = static_cast<float> (volumeDb.toString().getDoubleValue());
                    else if (! legacyVolume.isVoid())
                    {
                        const auto linearGain = static_cast<float> (legacyVolume.toString().getDoubleValue());
                        settings.volumeDb = linearGain <= 0.0f
                            ? -60.0f : juce::Decibels::gainToDecibels (linearGain, -60.0f);
                    }
                    if (! attack.isVoid()) settings.attack = static_cast<float> (attack.toString().getDoubleValue());
                    if (! sensitivity.isVoid())
                        settings.velocitySensitivity = static_cast<float> (sensitivity.toString().getDoubleValue());
                    if (! randomize.isVoid()) settings.randomizeHits = static_cast<bool> (randomize);
                    if (! receiveNoteOff.isVoid()) settings.receiveNoteOff = static_cast<bool> (receiveNoteOff);
                    if (! highPassEnabled.isVoid()) settings.highPassEnabled = static_cast<bool> (highPassEnabled);
                    if (! highPassFrequency.isVoid())
                        settings.highPassFrequency = static_cast<float> (highPassFrequency.toString().getDoubleValue());
                    if (! highPassQ.isVoid()) settings.highPassQ = static_cast<float> (highPassQ.toString().getDoubleValue());
                    if (! lowPassEnabled.isVoid()) settings.lowPassEnabled = static_cast<bool> (lowPassEnabled);
                    if (! lowPassFrequency.isVoid())
                        settings.lowPassFrequency = static_cast<float> (lowPassFrequency.toString().getDoubleValue());
                    if (! lowPassQ.isVoid()) settings.lowPassQ = static_cast<float> (lowPassQ.toString().getDoubleValue());
                    samplerProcessor.setPadSettings (midiBaseNote + index, settings);
                }
                samplerProcessor.replaceLockedClusters (std::move (runtime));
                const auto loadedPath = stringProperty (payload, "path");
                if (loadedPath.isNotEmpty())
                {
                    currentPresetName = juce::File (loadedPath).getFileNameWithoutExtension();
                    currentPresetPath = loadedPath;
                }
                statusMessage = "Loaded preset with " + juce::String (lockedClusters.size()) + " clusters.";
                appendConsole (statusMessage);
            }
            if (samplerPage != nullptr) samplerPage->reloadSelectedSettings();
        }
    }
    setBusy (false, statusMessage);
}

void DrumSamplerAudioProcessorEditor::setBusy (bool shouldBeBusy, const juce::String& message)
{
    busy = shouldBeBusy;
    statusMessage = message;
    refreshPages();
}

void DrumSamplerAudioProcessorEditor::appendConsole (const juce::String& message)
{
    console.moveCaretToEnd();
    console.insertTextAtCaret (message + "\n");
    console.moveCaretToEnd();
}

bool DrumSamplerAudioProcessorEditor::buildProcessorClusters (const juce::Array<juce::var>& source,
                                                              std::vector<DrumCluster>& result,
                                                              juce::String& error)
{
    std::vector<DrumCluster> clusters;
    clusters.reserve (static_cast<size_t> (source.size()));
    for (const auto& value : source)
    {
        DrumCluster cluster;
        cluster.uid = stringProperty (value, "uid");
        cluster.name = stringProperty (value, "name");
        cluster.piece = stringProperty (value, "piece");
        cluster.sourceClusterId = stringProperty (value, "source_cluster_id");
        cluster.sourceRunDir = stringProperty (value, "source_run_dir");
        cluster.clusterSize = property (value, "cluster_size").toString().getIntValue();
        const auto bank = getProperty (value, "bank");
        if (! bank.isArray() || bank.getArray()->isEmpty())
        {
            error = "Cluster " + cluster.name + " contains no audio hits.";
            return false;
        }
        for (const auto& bankHit : *bank.getArray())
        {
            const auto paths = getProperty (bankHit, "audio_paths");
            DrumHit hit;
            hit.memberIndex = property (bankHit, "member_index").toString().getIntValue();
            hit.sourceHitIndex = property (bankHit, "source_hit_index").toString().getIntValue();
            for (const auto& spec : { std::pair<const char*, DrumAudioVersion*> { "original", &hit.original },
                                      { "soft", &hit.soft }, { "loud", &hit.loud } })
            {
                const auto path = stringProperty (paths, spec.first);
                if (path.isEmpty() || ! readAudio (juce::File (path), *spec.second, error))
                    return false;
            }
            cluster.bank.push_back (std::move (hit));
        }
        clusters.push_back (std::move (cluster));
    }
    result = std::move (clusters);
    return true;
}

void DrumSamplerAudioProcessorEditor::applyLockedClusters (const juce::Array<juce::var>& clusters)
{
    std::vector<DrumCluster> runtime;
    juce::String error;
    if (! buildProcessorClusters (clusters, runtime, error))
    {
        appendConsole (error);
        return;
    }
    lockedClusters = clusters;
    samplerProcessor.replaceLockedClusters (std::move (runtime));
    refreshPages();
}

void DrumSamplerAudioProcessorEditor::refreshPages()
{
    storeEditorState();
    globalStatus.setText (statusMessage, juce::dontSendNotification);
    if (samplerPage != nullptr) samplerPage->refresh();
    if (lockedPage != nullptr) lockedPage->refresh();
    if (generationPage != nullptr) generationPage->refresh();
}

void DrumSamplerAudioProcessorEditor::setPresetName (const juce::String& name)
{
    if (currentPresetName == name) return;
    currentPresetName = name;
    storeEditorState();
}

void DrumSamplerAudioProcessorEditor::togglePendingRowSelection (int row)
{
    if (busy || row < 0 || row >= pendingClusters.size()) return;
    if (selectedPendingRows.contains (row))
        selectedPendingRows.removeRange (juce::Range<int> (row, row + 1));
    else
        selectedPendingRows.addRange (juce::Range<int> (row, row + 1));
    storeEditorState();
}

void DrumSamplerAudioProcessorEditor::clearPendingSelection()
{
    if (selectedPendingRows.isEmpty()) return;
    selectedPendingRows.clear();
    storeEditorState();
}

void DrumSamplerAudioProcessorEditor::storeEditorState()
{
    juce::Array<juce::var> selectedRows;
    for (int index = 0; index < selectedPendingRows.size(); ++index)
        selectedRows.add (selectedPendingRows[index]);
    const auto state = objectWith ({
        { "locked_clusters", juce::var (lockedClusters) },
        { "pending_clusters", juce::var (pendingClusters) },
        { "pending_style_words", pendingStyleWords },
        { "pending_seed", pendingSeed },
        { "pending_steps", pendingSteps },
        { "selected_pending_rows", juce::var (selectedRows) },
        { "preset_name", currentPresetName },
        { "preset_path", currentPresetPath },
        { "busy", busy ? 1 : 0 },
        { "current_operation", currentOperation },
        { "sampler_was_armed", samplerWasArmed ? 1 : 0 },
        { "clear_after_preset_save", clearAfterPresetSave ? 1 : 0 }
    });
    samplerProcessor.setEditorStateJson (juce::JSON::toString (state, false));
}

void DrumSamplerAudioProcessorEditor::timerCallback()
{
    consumeWorkerOutput();
    const auto workerRunning = samplerProcessor.isBackendProcessRunning();
    consumeWorkerOutput();
    if (busy && ! workerRunning && ! backendResultReceived)
    {
        appendConsole ("Python backend exited without a result.");
        const auto clearWasPending = clearAfterPresetSave;
        clearAfterPresetSave = false;
        statusMessage = clearWasPending
            ? "Preset save failed; kit was not cleared. See the console output."
            : "Backend operation failed. See the console output.";
        samplerProcessor.setArmed (samplerWasArmed);
        setBusy (false, statusMessage);
    }
    if (samplerPage != nullptr) samplerPage->refresh();
}
