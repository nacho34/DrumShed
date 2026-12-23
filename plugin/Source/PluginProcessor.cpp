#include "PluginProcessor.h"
#include "PluginEditor.h"

namespace
{
constexpr int midiBaseNote = 36;
constexpr double sourceSampleRate = 44100.0;
constexpr int stateMagic = 0x44534844;
constexpr int stateVersion = 2;
constexpr int maxStateClusters = 128 - midiBaseNote;
constexpr int maxStateHitsPerCluster = 64;
constexpr int maxStateAudioFrames = 44100 * 60;
constexpr int maxStoredBackendMessages = 4096;

void writeAudioVersion (juce::OutputStream& stream, const DrumAudioVersion& version)
{
    const auto frameCount = static_cast<int> (juce::jmax (version.left.size(), version.right.size()));
    stream.writeInt (frameCount);
    if (frameCount == 0) return;

    std::vector<float> interleaved (static_cast<size_t> (frameCount) * 2, 0.0f);
    for (int frame = 0; frame < frameCount; ++frame)
    {
        const auto index = static_cast<size_t> (frame);
        if (index < version.left.size()) interleaved[index * 2] = version.left[index];
        if (index < version.right.size()) interleaved[index * 2 + 1] = version.right[index];
    }
    stream.write (interleaved.data(), interleaved.size() * sizeof (float));
}

bool readAudioVersion (juce::InputStream& stream, DrumAudioVersion& version)
{
    const auto frameCount = stream.readInt();
    if (frameCount < 0 || frameCount > maxStateAudioFrames) return false;
    version.left.resize (static_cast<size_t> (frameCount));
    version.right.resize (static_cast<size_t> (frameCount));
    if (frameCount == 0) return true;

    std::vector<float> interleaved (static_cast<size_t> (frameCount) * 2);
    const auto bytes = interleaved.size() * sizeof (float);
    if (stream.read (interleaved.data(), bytes) != static_cast<int> (bytes)) return false;
    for (int frame = 0; frame < frameCount; ++frame)
    {
        const auto index = static_cast<size_t> (frame);
        version.left[index] = interleaved[index * 2];
        version.right[index] = interleaved[index * 2 + 1];
    }
    return true;
}

int peakLocation (const DrumAudioVersion& audio)
{
    const auto count = juce::jmax (audio.left.size(), audio.right.size());
    auto peak = 0.0f;
    auto location = 0;
    for (size_t index = 0; index < count; ++index)
    {
        const auto left = index < audio.left.size() ? std::abs (audio.left[index]) : 0.0f;
        const auto right = index < audio.right.size() ? std::abs (audio.right[index]) : 0.0f;
        const auto magnitude = juce::jmax (left, right);
        if (magnitude > peak)
        {
            peak = magnitude;
            location = static_cast<int> (index);
        }
    }
    return location;
}
}

void alignDrumClusterPeaks (std::vector<DrumHit>& hits)
{
    if (hits.empty()) return;
    std::vector<std::array<int, 3>> locations;
    locations.reserve (hits.size());
    auto target = 0;
    for (const auto& hit : hits)
    {
        const std::array<int, 3> peaks { peakLocation (hit.soft), peakLocation (hit.original), peakLocation (hit.loud) };
        target = juce::jmax (target, juce::jmax (peaks[0], juce::jmax (peaks[1], peaks[2])));
        locations.push_back (peaks);
    }
    for (size_t index = 0; index < hits.size(); ++index)
    {
        hits[index].alignedPeakSample = target;
        for (size_t version = 0; version < 3; ++version)
            hits[index].peakDelaysSamples[version] = target - locations[index][version];
    }
}

DrumSamplerAudioProcessor::DrumSamplerAudioProcessor()
    : AudioProcessor (BusesProperties().withOutput ("Output", juce::AudioChannelSet::stereo(), true))
{
    for (auto& value : pendingUiOn) value.store (0);
    for (auto& value : pendingUiOff) value.store (0);
    for (auto& value : padStates) value.store (0);
    for (auto& settings : padSettings) recalculateFilterCoefficients (settings);
}

DrumSamplerAudioProcessor::~DrumSamplerAudioProcessor()
{
    stopTimer();
    if (backendProcess.isRunning()) backendProcess.kill();
    if (backendRequestFile.existsAsFile()) backendRequestFile.deleteFile();
}

void DrumSamplerAudioProcessor::getStateInformation (juce::MemoryBlock& destinationData)
{
    std::vector<DrumCluster> clusters;
    std::array<DrumPadSettings, 128 - 36> settings {};
    juce::String stateJson;
    juce::StringArray queuedBackendMessages;
    {
        const std::scoped_lock lock (audioMutex);
        clusters = lockedClusters;
        settings = padSettings;
        stateJson = editorStateJson;
    }
    {
        const std::scoped_lock lock (backendMutex);
        queuedBackendMessages = backendMessages;
    }

    juce::MemoryOutputStream uncompressed;
    uncompressed.writeInt (stateMagic);
    uncompressed.writeInt (stateVersion);
    uncompressed.writeInt (static_cast<int> (clusters.size()));
    for (const auto& cluster : clusters)
    {
        uncompressed.writeString (cluster.uid);
        uncompressed.writeString (cluster.name);
        uncompressed.writeString (cluster.piece);
        uncompressed.writeString (cluster.sourceClusterId);
        uncompressed.writeString (cluster.sourceRunDir);
        uncompressed.writeInt (cluster.clusterSize);
        uncompressed.writeInt (static_cast<int> (cluster.bank.size()));
        for (const auto& hit : cluster.bank)
        {
            uncompressed.writeInt (hit.memberIndex);
            uncompressed.writeInt (hit.sourceHitIndex);
            writeAudioVersion (uncompressed, hit.original);
            writeAudioVersion (uncompressed, hit.soft);
            writeAudioVersion (uncompressed, hit.loud);
        }
    }

    for (const auto& item : settings)
    {
        uncompressed.writeFloat (item.volumeDb);
        uncompressed.writeFloat (item.attack);
        uncompressed.writeFloat (item.velocitySensitivity);
        uncompressed.writeBool (item.randomizeHits);
        uncompressed.writeBool (item.receiveNoteOff);
        uncompressed.writeBool (item.highPassEnabled);
        uncompressed.writeFloat (item.highPassFrequency);
        uncompressed.writeFloat (item.highPassQ);
        uncompressed.writeBool (item.lowPassEnabled);
        uncompressed.writeFloat (item.lowPassFrequency);
        uncompressed.writeFloat (item.lowPassQ);
    }
    uncompressed.writeString (stateJson);
    uncompressed.writeInt (queuedBackendMessages.size());
    for (const auto& message : queuedBackendMessages)
        uncompressed.writeString (message);

    juce::MemoryOutputStream compressed;
    {
        juce::GZIPCompressorOutputStream compressor (compressed, 3);
        compressor.write (uncompressed.getData(), uncompressed.getDataSize());
        compressor.flush();
    }
    destinationData.reset();
    destinationData.append (compressed.getData(), compressed.getDataSize());
}

void DrumSamplerAudioProcessor::setStateInformation (const void* data, int sizeInBytes)
{
    if (data == nullptr || sizeInBytes <= 0) return;

    juce::MemoryInputStream compressed (data, static_cast<size_t> (sizeInBytes), false);
    juce::GZIPDecompressorInputStream input (compressed);
    if (input.readInt() != stateMagic || input.readInt() != stateVersion) return;

    const auto clusterCount = input.readInt();
    if (clusterCount < 0 || clusterCount > maxStateClusters) return;
    std::vector<DrumCluster> restoredClusters;
    restoredClusters.reserve (static_cast<size_t> (clusterCount));
    for (int clusterIndex = 0; clusterIndex < clusterCount; ++clusterIndex)
    {
        DrumCluster cluster;
        cluster.uid = input.readString();
        cluster.name = input.readString();
        cluster.piece = input.readString();
        cluster.sourceClusterId = input.readString();
        cluster.sourceRunDir = input.readString();
        cluster.clusterSize = input.readInt();
        const auto hitCount = input.readInt();
        if (hitCount <= 0 || hitCount > maxStateHitsPerCluster) return;
        cluster.bank.reserve (static_cast<size_t> (hitCount));
        for (int hitIndex = 0; hitIndex < hitCount; ++hitIndex)
        {
            DrumHit hit;
            hit.memberIndex = input.readInt();
            hit.sourceHitIndex = input.readInt();
            if (! readAudioVersion (input, hit.original)
                || ! readAudioVersion (input, hit.soft)
                || ! readAudioVersion (input, hit.loud))
                return;
            cluster.bank.push_back (std::move (hit));
        }
        alignDrumClusterPeaks (cluster.bank);
        restoredClusters.push_back (std::move (cluster));
    }

    std::array<DrumPadSettings, 128 - 36> restoredSettings {};
    for (auto& item : restoredSettings)
    {
        item.volumeDb = input.readFloat();
        item.attack = input.readFloat();
        item.velocitySensitivity = input.readFloat();
        item.randomizeHits = input.readBool();
        item.receiveNoteOff = input.readBool();
        item.highPassEnabled = input.readBool();
        item.highPassFrequency = input.readFloat();
        item.highPassQ = input.readFloat();
        item.lowPassEnabled = input.readBool();
        item.lowPassFrequency = input.readFloat();
        item.lowPassQ = input.readFloat();
    }
    const auto restoredEditorState = input.readString();
    const auto messageCount = input.readInt();
    if (messageCount < 0 || messageCount > maxStoredBackendMessages) return;
    juce::StringArray restoredBackendMessages;
    for (int index = 0; index < messageCount; ++index)
        restoredBackendMessages.add (input.readString());

    {
        const std::scoped_lock lock (audioMutex);
        lockedClusters = std::move (restoredClusters);
        padSettings = restoredSettings;
        for (auto& item : padSettings) recalculateFilterCoefficients (item);
        editorStateJson = restoredEditorState;
        for (auto& voice : voices) voice = {};
        previewHits.clear();
        nextPreviewHit = 0;
        previewDelaySamples = 0;
        for (auto& state : padStates) state.store (0);
        armed.store (! lockedClusters.empty());
    }
    {
        const std::scoped_lock lock (backendMutex);
        backendMessages = std::move (restoredBackendMessages);
        backendOutputBuffer.clear();
        backendRequestFile = juce::File();
    }
}

void DrumSamplerAudioProcessor::setEditorStateJson (const juce::String& json)
{
    const std::scoped_lock lock (audioMutex);
    editorStateJson = json;
}

juce::String DrumSamplerAudioProcessor::getEditorStateJson() const
{
    const std::scoped_lock lock (audioMutex);
    return editorStateJson;
}

bool DrumSamplerAudioProcessor::startBackendProcess (const juce::StringArray& arguments,
                                                      const juce::File& requestFile)
{
    if (backendProcess.isRunning()) return false;
    backendRequestFile = requestFile;
    if (! backendProcess.start (arguments, juce::ChildProcess::wantStdOut | juce::ChildProcess::wantStdErr))
    {
        if (backendRequestFile.existsAsFile()) backendRequestFile.deleteFile();
        backendRequestFile = juce::File();
        return false;
    }
    startTimerHz (20);
    return true;
}

juce::StringArray DrumSamplerAudioProcessor::collectBackendMessages()
{
    pumpBackendProcess();
    const std::scoped_lock lock (backendMutex);
    auto messages = backendMessages;
    backendMessages.clear();
    return messages;
}

bool DrumSamplerAudioProcessor::isBackendProcessRunning()
{
    pumpBackendProcess();
    return backendProcess.isRunning();
}

void DrumSamplerAudioProcessor::timerCallback()
{
    pumpBackendProcess();
}

void DrumSamplerAudioProcessor::pumpBackendProcess()
{
    juce::StringArray completedLines;
    char bytes[8192];
    int count = 0;
    while ((count = backendProcess.readProcessOutput (bytes, static_cast<int> (sizeof (bytes)))) > 0)
    {
        backendOutputBuffer += juce::String::fromUTF8 (bytes, count);
        for (;;)
        {
            const auto newline = backendOutputBuffer.indexOfChar ('\n');
            if (newline < 0) break;
            const auto line = backendOutputBuffer.substring (0, newline).trim();
            backendOutputBuffer = backendOutputBuffer.substring (newline + 1);
            if (line.isNotEmpty()) completedLines.add (line);
        }
    }

    const auto stillRunning = backendProcess.isRunning();
    if (! stillRunning)
    {
        const auto trailing = backendOutputBuffer.trim();
        if (trailing.isNotEmpty()) completedLines.add (trailing);
        backendOutputBuffer.clear();
        if (backendRequestFile.existsAsFile()) backendRequestFile.deleteFile();
        backendRequestFile = juce::File();
        stopTimer();
    }

    if (! completedLines.isEmpty())
    {
        const std::scoped_lock lock (backendMutex);
        for (const auto& line : completedLines) backendMessages.add (line);
        if (backendMessages.size() > maxStoredBackendMessages)
            backendMessages.removeRange (0, backendMessages.size() - maxStoredBackendMessages);
    }
}

void DrumSamplerAudioProcessor::prepareToPlay (double sampleRate, int)
{
    hostSampleRate = sampleRate > 1000.0 ? sampleRate : sourceSampleRate;
    releaseSamples = juce::jmax (1, juce::roundToInt (hostSampleRate * 0.030));
    const std::scoped_lock lock (audioMutex);
    for (auto& settings : padSettings) recalculateFilterCoefficients (settings);
}

void DrumSamplerAudioProcessor::releaseResources() {}

bool DrumSamplerAudioProcessor::isBusesLayoutSupported (const BusesLayout& layouts) const
{
    return layouts.getMainOutputChannelSet() == juce::AudioChannelSet::stereo()
        || layouts.getMainOutputChannelSet() == juce::AudioChannelSet::mono();
}

void DrumSamplerAudioProcessor::replaceLockedClusters (std::vector<DrumCluster> clusters)
{
    armed.store (false);
    const std::scoped_lock lock (audioMutex);
    for (auto& voice : voices) voice = {};
    previewHits.clear();
    nextPreviewHit = 0;
    previewDelaySamples = 0;
    lockedClusters = std::move (clusters);
    for (auto& state : padStates) state.store (0);
    armed.store (! lockedClusters.empty());
}

void DrumSamplerAudioProcessor::triggerPadFromUi (int note, int velocity)
{
    if (note >= 0 && note < 128)
        pendingUiOn[static_cast<size_t> (note)].store (juce::jlimit (1, 127, velocity));
}

void DrumSamplerAudioProcessor::releasePadFromUi (int note)
{
    if (note >= 0 && note < 128)
        pendingUiOff[static_cast<size_t> (note)].store (1);
}

int DrumSamplerAudioProcessor::getPadState (int padIndex) const
{
    return padIndex >= 0 && padIndex < static_cast<int> (padStates.size())
        ? padStates[static_cast<size_t> (padIndex)].load() : 0;
}

DrumPadSettings DrumSamplerAudioProcessor::getPadSettings (int midiNote) const
{
    const auto index = midiNote - midiBaseNote;
    if (index < 0 || index >= static_cast<int> (padSettings.size())) return {};
    const std::scoped_lock lock (audioMutex);
    return padSettings[static_cast<size_t> (index)];
}

void DrumSamplerAudioProcessor::setPadSettings (int midiNote, const DrumPadSettings& requested)
{
    const auto index = midiNote - midiBaseNote;
    if (index < 0 || index >= static_cast<int> (padSettings.size())) return;
    const std::scoped_lock lock (audioMutex);
    auto settings = requested;
    settings.volumeDb = juce::jlimit (-60.0f, 6.0f, settings.volumeDb);
    settings.attack = juce::jlimit (0.0f, 1.0f, settings.attack);
    settings.velocitySensitivity = juce::jlimit (0.0f, 1.0f, settings.velocitySensitivity);
    settings.highPassFrequency = juce::jlimit (20.0f, static_cast<float> (hostSampleRate * 0.45), settings.highPassFrequency);
    settings.lowPassFrequency = juce::jlimit (20.0f, static_cast<float> (hostSampleRate * 0.45), settings.lowPassFrequency);
    settings.highPassQ = juce::jlimit (0.1f, 10.0f, settings.highPassQ);
    settings.lowPassQ = juce::jlimit (0.1f, 10.0f, settings.lowPassQ);
    recalculateFilterCoefficients (settings);
    padSettings[static_cast<size_t> (index)] = settings;
}

void DrumSamplerAudioProcessor::resetPadSettings()
{
    const std::scoped_lock lock (audioMutex);
    for (auto& settings : padSettings)
    {
        settings = DrumPadSettings {};
        recalculateFilterCoefficients (settings);
    }
}

DrumBiquadCoefficients DrumSamplerAudioProcessor::makeBiquad (bool highPass, float frequency,
                                                              float q, double sampleRate)
{
    const auto cutoff = juce::jlimit (20.0, sampleRate * 0.45, static_cast<double> (frequency));
    const auto omega = 2.0 * juce::MathConstants<double>::pi * cutoff / sampleRate;
    const auto cosine = std::cos (omega);
    const auto sine = std::sin (omega);
    const auto alpha = sine / (2.0 * juce::jmax (0.1f, q));
    const auto a0 = 1.0 + alpha;
    DrumBiquadCoefficients result;
    if (highPass)
    {
        result.b0 = static_cast<float> (((1.0 + cosine) * 0.5) / a0);
        result.b1 = static_cast<float> (-(1.0 + cosine) / a0);
        result.b2 = result.b0;
    }
    else
    {
        result.b0 = static_cast<float> (((1.0 - cosine) * 0.5) / a0);
        result.b1 = static_cast<float> ((1.0 - cosine) / a0);
        result.b2 = result.b0;
    }
    result.a1 = static_cast<float> ((-2.0 * cosine) / a0);
    result.a2 = static_cast<float> ((1.0 - alpha) / a0);
    return result;
}

void DrumSamplerAudioProcessor::recalculateFilterCoefficients (DrumPadSettings& settings)
{
    settings.highPass = makeBiquad (true, settings.highPassFrequency, settings.highPassQ, hostSampleRate);
    settings.lowPass = makeBiquad (false, settings.lowPassFrequency, settings.lowPassQ, hostSampleRate);
}

float DrumSamplerAudioProcessor::processBiquad (float input, BiquadState& state,
                                                const DrumBiquadCoefficients& coefficients)
{
    const auto output = coefficients.b0 * input + coefficients.b1 * state.x1 + coefficients.b2 * state.x2
                      - coefficients.a1 * state.y1 - coefficients.a2 * state.y2;
    state.x2 = state.x1;
    state.x1 = input;
    state.y2 = state.y1;
    state.y1 = output;
    return output;
}

void DrumSamplerAudioProcessor::setPreviewHits (std::vector<DrumHit> hits)
{
    alignDrumClusterPeaks (hits);
    const std::scoped_lock lock (audioMutex);
    for (auto& voice : voices)
        if (voice.preview) voice = {};
    previewHits = std::move (hits);
    nextPreviewHit = 0;
    previewDelaySamples = 0;
}

void DrumSamplerAudioProcessor::clearPreview()
{
    const std::scoped_lock lock (audioMutex);
    for (auto& voice : voices)
        if (voice.preview) voice = {};
    previewHits.clear();
    nextPreviewHit = 0;
    previewDelaySamples = 0;
}

float DrumSamplerAudioProcessor::sampleVersion (const DrumAudioVersion& audio, double position, int channel)
{
    const auto& samples = channel == 0 ? audio.left : audio.right;
    if (samples.empty() || position < 0.0 || position >= static_cast<double> (samples.size()))
        return 0.0f;
    const auto index = static_cast<size_t> (position);
    const auto next = juce::jmin (index + 1, samples.size() - 1);
    const auto fraction = static_cast<float> (position - static_cast<double> (index));
    return samples[index] + fraction * (samples[next] - samples[index]);
}

void DrumSamplerAudioProcessor::noteOn (int note, int velocity)
{
    if (! armed.load() || velocity <= 0 || note < midiBaseNote)
        return;

    const auto clusterIndex = static_cast<size_t> (note - midiBaseNote);
    if (clusterIndex >= lockedClusters.size())
        return;
    auto& cluster = lockedClusters[clusterIndex];
    if (cluster.bank.empty())
        return;

    randomState = randomState * 1664525u + 1013904223u;
    const auto& settings = padSettings[clusterIndex];
    auto hitIndex = settings.randomizeHits ? static_cast<size_t> (randomState % cluster.bank.size()) : 0;
    auto& hit = cluster.bank[hitIndex];
    auto it = std::find_if (voices.begin(), voices.end(), [] (const Voice& voice) { return ! voice.active; });
    if (it == voices.end())
        it = voices.begin();
    const auto rawVelocity = static_cast<float> (velocity) / 127.0f;
    const auto expression = 0.5f + settings.velocitySensitivity * (rawVelocity - 0.5f);
    const auto velocityGain = 0.5f * (1.0f - settings.velocitySensitivity)
                            + settings.velocitySensitivity * std::pow (rawVelocity, 1.4f);
    *it = Voice {};
    it->hit = &hit;
    const auto padGain = settings.volumeDb <= -60.0f
        ? 0.0f : juce::Decibels::decibelsToGain (settings.volumeDb);
    it->gain = velocityGain * padGain;
    it->expression = expression;
    it->attack = settings.attack;
    it->stopOnNoteOff = settings.receiveNoteOff;
    it->note = note;
    it->active = true;
    if (note >= midiBaseNote && note < midiBaseNote + 16)
        padStates[static_cast<size_t> (note - midiBaseNote)].store (1);
}

void DrumSamplerAudioProcessor::noteOff (int note)
{
    for (auto& voice : voices)
        if (voice.active && ! voice.preview && voice.note == note
            && voice.stopOnNoteOff && voice.releaseRemaining < 0)
            voice.releaseRemaining = releaseSamples;
    if (note >= midiBaseNote && note < midiBaseNote + 16)
        padStates[static_cast<size_t> (note - midiBaseNote)].store (0);
}

void DrumSamplerAudioProcessor::launchPreviewIfReady()
{
    if (nextPreviewHit >= static_cast<int> (previewHits.size()))
        return;
    const auto previewVoice = std::find_if (voices.begin(), voices.end(), [] (const Voice& voice)
    {
        return voice.active && voice.preview;
    });
    if (previewVoice != voices.end() || previewDelaySamples > 0)
        return;
    auto it = std::find_if (voices.begin(), voices.end(), [] (const Voice& voice) { return ! voice.active; });
    if (it == voices.end())
        return;
    auto& hit = previewHits[static_cast<size_t> (nextPreviewHit++)];
    *it = Voice {};
    it->hit = &hit;
    it->gain = 1.0f;
    it->expression = 0.5f;
    it->active = true;
    it->preview = true;
}

void DrumSamplerAudioProcessor::renderRange (juce::AudioBuffer<float>& output, int start, int end)
{
    const auto increment = sourceSampleRate / hostSampleRate;
    const auto outputChannels = output.getNumChannels();
    for (auto& voice : voices)
    {
        if (! voice.active || voice.hit == nullptr)
            continue;
        const auto& hit = *voice.hit;
        auto maxLength = static_cast<size_t> (0);
        const std::array<const DrumAudioVersion*, 3> versions { &hit.soft, &hit.original, &hit.loud };
        for (size_t version = 0; version < versions.size(); ++version)
            maxLength = juce::jmax (maxLength, versions[version]->left.size()
                + static_cast<size_t> (hit.peakDelaysSamples[version]));
        for (int frame = start; frame < end && voice.active; ++frame)
        {
            if (voice.position >= static_cast<double> (maxLength))
            {
                voice.active = false;
                break;
            }

            float sampleLeft = 0.0f;
            float sampleRight = 0.0f;
            const auto softPosition = voice.position - hit.peakDelaysSamples[0];
            const auto originalPosition = voice.position - hit.peakDelaysSamples[1];
            const auto loudPosition = voice.position - hit.peakDelaysSamples[2];
            if (voice.expression <= 0.5f)
            {
                const auto mix = voice.expression * 2.0f;
                sampleLeft = sampleVersion (hit.soft, softPosition, 0) * (1.0f - mix)
                           + sampleVersion (hit.original, originalPosition, 0) * mix;
                sampleRight = sampleVersion (hit.soft, softPosition, 1) * (1.0f - mix)
                            + sampleVersion (hit.original, originalPosition, 1) * mix;
            }
            else
            {
                const auto mix = (voice.expression - 0.5f) * 2.0f;
                sampleLeft = sampleVersion (hit.original, originalPosition, 0) * (1.0f - mix)
                           + sampleVersion (hit.loud, loudPosition, 0) * mix;
                sampleRight = sampleVersion (hit.original, originalPosition, 1) * (1.0f - mix)
                            + sampleVersion (hit.loud, loudPosition, 1) * mix;
            }

            auto attackEnvelope = 1.0f;
            if (voice.attack < 0.5f)
            {
                const auto fadeLength = (0.5f - voice.attack) * 0.020f * static_cast<float> (sourceSampleRate);
                if (fadeLength > 0.0f && voice.position < fadeLength)
                {
                    const auto phase = static_cast<float> (voice.position / fadeLength);
                    attackEnvelope = phase * phase * (3.0f - 2.0f * phase);
                }
            }
            else if (voice.attack > 0.5f)
            {
                const auto sigma = 0.006 * sourceSampleRate;
                const auto distance = (voice.position - hit.alignedPeakSample) / sigma;
                const auto strength = (voice.attack - 0.5f) * 1.6f;
                attackEnvelope = static_cast<float> (1.0 + strength * std::exp (-0.5 * distance * distance));
            }

            if (voice.note >= midiBaseNote && voice.note - midiBaseNote < static_cast<int> (padSettings.size()))
            {
                const auto& settings = padSettings[static_cast<size_t> (voice.note - midiBaseNote)];
                if (settings.highPassEnabled)
                {
                    sampleLeft = processBiquad (sampleLeft, voice.highPassLeft, settings.highPass);
                    sampleRight = processBiquad (sampleRight, voice.highPassRight, settings.highPass);
                }
                if (settings.lowPassEnabled)
                {
                    sampleLeft = processBiquad (sampleLeft, voice.lowPassLeft, settings.lowPass);
                    sampleRight = processBiquad (sampleRight, voice.lowPassRight, settings.lowPass);
                }
            }

            auto envelope = 1.0f;
            if (voice.releaseRemaining >= 0)
            {
                envelope = static_cast<float> (voice.releaseRemaining) / static_cast<float> (releaseSamples);
                if (--voice.releaseRemaining <= 0)
                {
                    voice.active = false;
                    voice.releaseRemaining = 0;
                }
            }
            output.addSample (0, frame, sampleLeft * voice.gain * envelope * attackEnvelope);
            if (outputChannels > 1)
                output.addSample (1, frame, sampleRight * voice.gain * envelope * attackEnvelope);
            voice.position += increment;
        }
    }
}

void DrumSamplerAudioProcessor::processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midiMessages)
{
    juce::ScopedNoDenormals noDenormals;
    buffer.clear();
    const std::scoped_lock lock (audioMutex);

    const auto previewWasActiveAtBlockStart = std::any_of (voices.begin(), voices.end(), [] (const Voice& voice)
    {
        return voice.active && voice.preview;
    });

    for (int note = 0; note < 128; ++note)
    {
        const auto velocity = pendingUiOn[static_cast<size_t> (note)].exchange (0);
        if (velocity > 0) noteOn (note, velocity);
        if (pendingUiOff[static_cast<size_t> (note)].exchange (0) != 0) noteOff (note);
    }

    int cursor = 0;
    for (const auto metadata : midiMessages)
    {
        const auto eventPosition = juce::jlimit (cursor, buffer.getNumSamples(), metadata.samplePosition);
        renderRange (buffer, cursor, eventPosition);
        cursor = eventPosition;
        const auto message = metadata.getMessage();
        if (message.isNoteOn()) noteOn (message.getNoteNumber(), message.getVelocity());
        else if (message.isNoteOff()) noteOff (message.getNoteNumber());
    }
    renderRange (buffer, cursor, buffer.getNumSamples());

    if (previewDelaySamples > 0)
        previewDelaySamples = juce::jmax (0, previewDelaySamples - buffer.getNumSamples());
    const auto previewStillActive = std::any_of (voices.begin(), voices.end(), [] (const Voice& voice)
    {
        return voice.active && voice.preview;
    });
    if (previewWasActiveAtBlockStart && ! previewStillActive
        && nextPreviewHit < static_cast<int> (previewHits.size()))
        previewDelaySamples = juce::roundToInt (hostSampleRate * 0.12);
    launchPreviewIfReady();

    for (int channel = 0; channel < buffer.getNumChannels(); ++channel)
    {
        auto* data = buffer.getWritePointer (channel);
        for (int frame = 0; frame < buffer.getNumSamples(); ++frame)
        {
            const auto magnitude = std::abs (data[frame]);
            if (magnitude > 0.85f)
            {
                const auto compressed = 0.85f + 0.13f * std::tanh ((magnitude - 0.85f) / 0.13f);
                data[frame] = std::copysign (compressed, data[frame]);
            }
        }
    }
    midiMessages.clear();
}

juce::AudioProcessorEditor* DrumSamplerAudioProcessor::createEditor()
{
    return new DrumSamplerAudioProcessorEditor (*this);
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new DrumSamplerAudioProcessor();
}
