/*
 ==============================================================================

 This file is part of the mcfx (Multichannel Effects) plug-in suite.
 Copyright (c) 2013/2014 - Matthias Kronlachner
 www.matthiaskronlachner.com

 Permission is granted to use this software under the terms of:
 the GPL v2 (or any later version)

 Details of these licenses can be found at: www.gnu.org/licenses

 mcfx is distributed in the hope that it will be useful, but WITHOUT ANY
 WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR
 A PARTICULAR PURPOSE.  See the GNU General Public License for more details.

 ==============================================================================
 */

#ifndef PLUGINPROCESSOR_H_INCLUDED
#define PLUGINPROCESSOR_H_INCLUDED

#include "JuceHeader.h"
#include "mcfx_buses.h"
#include "EqChain.h"
#include "DynamicDetector.h"
#include "SpectrumAnalyzer.h"
#include "CQTAnalyzer.h"
#include <map>
#include <array>
#include <atomic>
#include <set>

// A path key is (input_channel, output_channel)
using PathKey = std::pair<int, int>;

/** Simple integer delay line for latency compensation (one mono signal). */
struct CompDelay
{
    std::vector<float> buf;
    int pos = 0;
    void prepare(int n) { buf.assign((size_t) jmax(0, n), 0.f); pos = 0; }
    int  length() const { return (int) buf.size(); }
    void processBlock(float* data, int numSamples)
    {
        int sz = (int) buf.size();
        if (sz == 0) return;
        for (int i = 0; i < numSamples; ++i)
        {
            float in = data[i];
            data[i] = buf[(size_t) pos];   // sz-sample-old value
            buf[(size_t) pos] = in;
            pos = (pos + 1) % sz;
        }
    }
};

/** Host-automatable parameters: 4 (Freq, Q, Gain, Enable) per diagonal band. */
static constexpr int kMimoEqMaxAutomatedBands = 24;
static constexpr int kMimoEqNumAutomatedParams = kMimoEqMaxAutomatedBands * 4;

/** Holds the complete processing state used exclusively by the audio thread.
    Built on the GUI thread and published lock-free via atomic pointer swap. */
struct ProcessingState
{
    OwnedArray<EqChain> diagChannelChains;            // per-channel diagonal copies
    std::set<int> diagChannelMask;                     // empty = all; 1-based channel set
    std::map<PathKey, EqChain*> pathChains;            // raw ptrs into ownedPathChains
    OwnedArray<EqChain> ownedPathChains;               // owns the path chain objects
    OwnedArray<DynamicDetector> diagLinkedDyn;        // shared detectors for linked diagonal bands

    // --- Latency compensation (lookahead + FIR) ---
    int globalLatency = 0;                             // G = reported plugin latency
    std::vector<CompDelay> outComp;                    // per output channel: align to G
    std::map<PathKey, CompDelay> pathComp;            // per path: align contributions before summing

    // --- Parameter hand-over (model -> audio thread) ---
    // The audio thread never reads the model: the model is edited on the
    // message thread while audio runs, and copying a band's coefficient
    // vectors from it mid-edit read freed memory. Instead the model's
    // parameters are copied into these staging chains (same band structure
    // as the processing copies) by a non-audio thread under stagingLock, and
    // the audio thread copies them on with a try-lock; if the lock is busy it
    // retries on the next block.
    EqChain stagingDiag;
    std::map<PathKey, EqChain*> stagingPaths;          // raw ptrs into ownedStagingPaths
    OwnedArray<EqChain> ownedStagingPaths;
    SpinLock stagingLock;
    std::atomic<bool> stagingDirty { false };
    // Which host-automation change each staged parameter already contains
    // (see Mcfx_mimoeqAudioProcessor::autoGen_). Guarded by stagingLock.
    std::array<uint32, (size_t) kMimoEqNumAutomatedParams> stagingGen {};
};

class Mcfx_mimoeqAudioProcessor : public AudioProcessor,
                                   public ChangeBroadcaster,
                                   private AudioProcessorValueTreeState::Listener,
                                   private AsyncUpdater
{
public:
    Mcfx_mimoeqAudioProcessor();
    ~Mcfx_mimoeqAudioProcessor();

    void prepareToPlay(double sampleRate, int samplesPerBlock) override;
    void releaseResources() override;
    bool isBusesLayoutSupported (const BusesLayout& layouts) const override;

   #if MCFX_MULTICHANNEL_BUILD
    MCFX_MULTICHANEL_APPLY_BUS_LAYOUTS_OVERRIDE
   #endif

    void processBlock(AudioSampleBuffer& buffer, MidiBuffer& midiMessages) override;

    AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }

    const String getName() const override { return JucePlugin_Name; }

    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 0.0; }

    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const String getProgramName(int) override { return {}; }
    void changeProgramName(int, const String&) override {}

    void getStateInformation(MemoryBlock& destData) override;
    void setStateInformation(const void* data, int sizeInBytes) override;

    // Per-path chain access (model — message thread only)
    EqChain* getChainForPath(int inCh, int outCh);
    EqChain* getOrCreateChainForPath(int inCh, int outCh);
    const std::map<PathKey, EqChain*>& getAllPaths() const { return pathChains_; }
    bool removePathChain(int inCh, int outCh);
    std::vector<PathKey> getPathKeys() const;

    // --- VST3 Parameter Automation (diagonal chain) ---
    AudioProcessorValueTreeState apvts;
    static constexpr int kMaxAutomatedBands = kMimoEqMaxAutomatedBands;

    /** Live dynamic gain offset (dB) for diagonal band `band`, for GUI metering.
        Written lock-free by the audio thread (from audio-thread-owned processing
        copies only), read by the GUI. Returns 0 when out of range / not dynamic. */
    float getDiagDynMeter(int band) const
    {
        return (band >= 0 && band < kMaxAutomatedBands)
                   ? diagDynMeter_[(size_t)band].load(std::memory_order_relaxed)
                   : 0.f;
    }
    /** Push current diagonal chain parameter values to APVTS (call after any model change). */
    void syncModelToAPVTS();

    // Diagonal chain model (message thread only; the audio thread never reads it)
    EqChain& getDiagonalChain() { return diagonalChain_; }

    // Diagonal channel mask: empty = all channels, otherwise only listed channels (1-based)
    const std::set<int>& getDiagChannelMask() const { return diagChannelMask_; }
    void setDiagChannelMask(const std::set<int>& mask) { diagChannelMask_ = mask; }
    bool isDiagChannelEnabled(int ch1based) const
    {
        return diagChannelMask_.empty() || diagChannelMask_.count(ch1based) > 0;
    }

    // Editor view state (persisted across GUI close/reopen)
    bool editorDiagonalMode = true;
    PathKey editorSelectedPath { 1, 1 };
    int editorSelectedBand = -1;
    bool editorRoutingMatrixView = false; // true = matrix, false = wires
    int editorRoutingPopupW = 0;  // 0 = use default
    int editorRoutingPopupH = 0;

    // Load/save
    bool loadConfigFromFile(const File& file);
    bool saveConfigToFile(const File& file);

    // --- Spectrum Analyzer ---
    SpectrumAnalyzer& getInputAnalyzer() { return inputAnalyzer_; }
    SpectrumAnalyzer& getOutputAnalyzer() { return outputAnalyzer_; }
    /** Constant-Q analyzer feeding the spectrogram (log-spaced bins). */
    CQTAnalyzer& getCQTAnalyzer() { return cqtAnalyzer_; }
    bool isAnalyzerEnabled() const { return analyzerEnabled_.load(std::memory_order_relaxed); }
    void setAnalyzerEnabled(bool on) { analyzerEnabled_.store(on, std::memory_order_relaxed); }
    bool editorAnalyzerOn = false;       // persisted toggle state
    int editorAnalyzerChannel = 0;       // 0 = sum, 1..N = specific channel
    bool analyzerAutoNormalize = true;    // normalize to 0dB peak
    float analyzerOffset = 0.f;          // dB offset (when auto-normalize is off)
    bool editorSpectrogramOn = false;     // persisted: spectrogram vs spectrum view
    bool editorSpectroPost = false;       // persisted: false = pre-EQ, true = post-EQ source
    float editorSpectroSpanSec = 10.f;    // persisted: seconds of history the spectrogram shows
    bool editorPhaseOn = false;          // persisted phase-graph toggle state

    double getSampleRate_() const { return currentSampleRate_; }
    int getNumChannels_() const
    {
#if MCFX_MULTICHANNEL_BUILD
        // Single-binary multichannel build: return the channel count the host
        // actually negotiated, so routing / path editors only show those.
        return getTotalNumInputChannels();
#elif defined(NUM_CHANNELS)
        return NUM_CHANNELS;
#else
        return getTotalNumInputChannels();
#endif
    }

    /** Full rebuild: builds a new ProcessingState on the GUI thread and
        publishes it lock-free for the audio thread to pick up. */
    void rebuildProcessingChains();

    /** Convenience — same as rebuildProcessingChains(). */
    void requestRebuild() { rebuildProcessingChains(); }

    /** Lightweight parameter sync: propagates parameter changes to per-channel
        copies without rebuilding (preserves filter state for click-free updates).
        If the change moves any chain's latency (a band with an FIR or lookahead
        switched on or off, a lookahead time changed), a full rebuild is queued
        as well, since latency accounting and compensation are only worked out
        there. Not for the audio thread: host automation reaches the processing
        copies through parameterChanged() instead. */
    void requestParameterSync();

    // --- Undo / Redo ---
    String captureState();                // serialize current state to JSON string
    void restoreState(const String& s);   // deserialize and rebuild
    void pushUndoState();                 // capture current → undoStack_, clear redo
    bool undo();
    bool redo();
    bool canUndo() const { return !undoStack_.empty(); }
    bool canRedo() const { return !redoStack_.empty(); }

private:
    // ---- APVTS ----
    AudioProcessorValueTreeState::ParameterLayout createParameters();
    void parameterChanged(const String& parameterID, float newValue) override;

    // Host automation can arrive on any thread, the audio thread included, so
    // parameterChanged() touches nothing but these atomics. The audio thread
    // applies a changed parameter to its processing copies at the start of the
    // next block; the model follows on the message thread.
    std::array<std::atomic<float>*, (size_t) kMimoEqNumAutomatedParams> rawParams_ {};
    std::array<std::atomic<uint32>, (size_t) kMimoEqNumAutomatedParams> autoGen_ {};  // bumped per change
    std::array<std::atomic<uint8>, (size_t) kMaxAutomatedBands> audioDirty_ {};       // for the audio thread
    std::array<std::atomic<uint8>, (size_t) kMaxAutomatedBands> modelDirty_ {};       // for the model
    std::array<uint32, (size_t) kMimoEqNumAutomatedParams> modelGen_ {};              // under modelLock_
    static void applyAutomatedParam(EqBand& band, int param, float value);
    bool applyPendingAutomationToModel();   // modelLock_ held; true if anything changed
    void flushAutomationToModel();          // not on the audio thread
    void syncStaging();                     // modelLock_ held
    std::atomic<bool> rebuildQueued_ { false };

    // Serialises the processor's own model access between non-audio threads
    // (hosts load and save state off the message thread). Never taken on the
    // audio thread. Do not call into the APVTS while holding it: the APVTS
    // calls parameterChanged() with its own locks held.
    CriticalSection modelLock_;
    ProcessingState* latestState_ = nullptr;   // newest built state; under modelLock_

    // ---- Model data (non-audio threads only) ----
    EqChain diagonalChain_;
    std::set<int> diagChannelMask_;   // empty = all channels; otherwise 1-based channel set
    std::map<PathKey, EqChain*> pathChains_;
    OwnedArray<EqChain> ownedPathChains_;

    // ---- Lock-free processing state ----
    // GUI builds a new ProcessingState*, publishes via pendingState_.
    // Audio thread picks it up, stashes old state in garbageState_ for GUI to delete.
    ProcessingState* activeState_ = nullptr;                     // audio thread only
    std::atomic<ProcessingState*> pendingState_ { nullptr };     // GUI → audio
    std::atomic<ProcessingState*> garbageState_ { nullptr };     // audio → GUI (for deletion)

    double currentSampleRate_ = 48000.0;
    int currentBlockSize_ = 512;

    AudioSampleBuffer workBuffer_;
    AudioSampleBuffer inputSnapshot_; // saved input for cross-path reads
    AudioSampleBuffer tempBuffer_;    // single-channel scratch buffer for MIMO paths
    std::vector<bool> mimoOutputMask_; // pre-allocated per-channel MIMO output mask

    void doParamSyncIfNeeded();

    int lastReportedLatency_ = -1;   // gate setLatencySamples() to actual changes

    // Fingerprint of every chain's latency in the model, as of the last full
    // rebuild. requestParameterSync() compares against it to catch changes
    // that the lightweight sync can't handle. Reads the model: modelLock_ held.
    uint32 computeLatencySignature() const;
    std::atomic<uint32> latencySignatureAtRebuild_ { 0 };
    void handleAsyncUpdate() override;

    // Live dynamic-offset meters for the diagonal chain (audio→GUI, lock-free).
    std::array<std::atomic<float>, kMaxAutomatedBands> diagDynMeter_ {};

    // Click-free undo/redo helpers
    bool canSyncRestore(const String& targetState) const;
    void syncRestoreState(const String& targetState);

    // Undo/redo stacks (JSON strings)
    std::vector<String> undoStack_;
    std::vector<String> redoStack_;
    static constexpr int kMaxUndoSteps = 100;

    // Spectrum analyzers
    SpectrumAnalyzer inputAnalyzer_;
    SpectrumAnalyzer outputAnalyzer_;
    CQTAnalyzer      cqtAnalyzer_;      // spectrogram only; kernels built on first use
    std::atomic<bool> analyzerEnabled_ { false };

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(Mcfx_mimoeqAudioProcessor)
};

#endif
