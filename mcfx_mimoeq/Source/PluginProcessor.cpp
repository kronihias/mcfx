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

#include "PluginProcessor.h"
#include "PluginEditor.h"
#include "mcfx_buses.h"
#include "ConvolverSafeMode.h"

Mcfx_mimoeqAudioProcessor::Mcfx_mimoeqAudioProcessor()
    : AudioProcessor (
#if MCFX_MULTICHANNEL_BUILD
          MCFX_MULTICHANEL_BUSES
#else
          BusesProperties()
              .withInput  ("Input",  juce::AudioChannelSet::discreteChannels(NUM_CHANNELS), true)
              .withOutput ("Output", juce::AudioChannelSet::discreteChannels(NUM_CHANNELS), true)
#endif
      ),
      apvts(*this, nullptr, "PARAMETERS", createParameters())
{
    // Long FIR bands: safe-mode convolution in hosts that send irregular
    // blocks (as mcfx_convolver does). Before any band is prepared.
    EqBand::setConvolverSafeMode (mcfx::convolverNeedsSafeMode());

    // Register APVTS parameter listeners for host automation
    for (int i = 1; i <= kMaxAutomatedBands; ++i)
    {
        String prefix = "B" + String(i).paddedLeft('0', 2) + "_";
        apvts.addParameterListener(prefix + "Freq", this);
        apvts.addParameterListener(prefix + "Q", this);
        apvts.addParameterListener(prefix + "Gain", this);
        apvts.addParameterListener(prefix + "Enable", this);

        const size_t base = (size_t) (i - 1) * 4;
        rawParams_[base + 0] = apvts.getRawParameterValue(prefix + "Freq");
        rawParams_[base + 1] = apvts.getRawParameterValue(prefix + "Q");
        rawParams_[base + 2] = apvts.getRawParameterValue(prefix + "Gain");
        rawParams_[base + 3] = apvts.getRawParameterValue(prefix + "Enable");
    }

    // Default 6 bands like mcfx_filter: HP, low shelf, peak1, peak2, high shelf, LP
    // All neutral settings, HP/LP disabled by default

    // Band 1: High Pass (low cut)
    auto* hp = diagonalChain_.addBand();
    hp->setType(EqBandType::IIR);
    hp->setIIRSubType(IIRSubType::HighPass);
    hp->setFrequency(48.f);
    hp->setQ(0.707f);
    hp->setGainDB(0.f);
    hp->setDiagonal(true);
    hp->setEnabled(false);

    // Band 2: Low Shelf
    auto* ls = diagonalChain_.addBand();
    ls->setType(EqBandType::IIR);
    ls->setIIRSubType(IIRSubType::LowShelf);
    ls->setFrequency(94.f);
    ls->setQ(0.707f);
    ls->setGainDB(0.f);
    ls->setDiagonal(true);

    // Band 3: Peak 1
    auto* pk1 = diagonalChain_.addBand();
    pk1->setType(EqBandType::IIR);
    pk1->setIIRSubType(IIRSubType::Peak);
    pk1->setFrequency(186.f);
    pk1->setQ(0.707f);
    pk1->setGainDB(0.f);
    pk1->setDiagonal(true);

    // Band 4: Peak 2
    auto* pk2 = diagonalChain_.addBand();
    pk2->setType(EqBandType::IIR);
    pk2->setIIRSubType(IIRSubType::Peak);
    pk2->setFrequency(1428.f);
    pk2->setQ(0.707f);
    pk2->setGainDB(0.f);
    pk2->setDiagonal(true);

    // Band 5: High Shelf
    auto* hs = diagonalChain_.addBand();
    hs->setType(EqBandType::IIR);
    hs->setIIRSubType(IIRSubType::HighShelf);
    hs->setFrequency(2817.f);
    hs->setQ(0.707f);
    hs->setGainDB(0.f);
    hs->setDiagonal(true);

    // Band 6: Low Pass (high cut)
    auto* lp = diagonalChain_.addBand();
    lp->setType(EqBandType::IIR);
    lp->setIIRSubType(IIRSubType::LowPass);
    lp->setFrequency(10960.f);
    lp->setQ(0.707f);
    lp->setGainDB(0.f);
    lp->setDiagonal(true);
    lp->setEnabled(false);

    syncModelToAPVTS();
}

Mcfx_mimoeqAudioProcessor::~Mcfx_mimoeqAudioProcessor()
{
    cancelPendingUpdate();
    delete activeState_;
    delete pendingState_.load(std::memory_order_acquire);
    delete garbageState_.load(std::memory_order_acquire);
}

void Mcfx_mimoeqAudioProcessor::prepareToPlay(double sampleRate, int samplesPerBlock)
{
    currentSampleRate_ = sampleRate;
    currentBlockSize_ = samplesPerBlock;
    workBuffer_.setSize(getTotalNumInputChannels(), samplesPerBlock);
    inputSnapshot_.setSize(getTotalNumInputChannels(), samplesPerBlock);
    tempBuffer_.setSize(1, samplesPerBlock);
    mimoOutputMask_.assign(getTotalNumInputChannels(), false);

    int numCh = getTotalNumInputChannels();
    inputAnalyzer_.prepare(sampleRate, numCh);
    outputAnalyzer_.prepare(sampleRate, numCh);

    rebuildProcessingChains();
}

void Mcfx_mimoeqAudioProcessor::releaseResources()
{
}

bool Mcfx_mimoeqAudioProcessor::isBusesLayoutSupported (const BusesLayout& layouts) const
{
#if MCFX_MULTICHANNEL_BUILD
    return mcfx::isMultichannelLayoutSupported (layouts, NUM_CHANNELS, wrapperType);
#else
    return layouts.getMainInputChannelSet().size()  == NUM_CHANNELS
        && layouts.getMainOutputChannelSet().size() == NUM_CHANNELS;
#endif
}

uint32 Mcfx_mimoeqAudioProcessor::computeLatencySignature() const
{
    const double sr = currentSampleRate_;
    uint32 sig = 2166136261u;   // FNV-1a over (chain, latency) pairs
    auto mix = [&sig](int v) { sig = (sig ^ (uint32) v) * 16777619u; };

    mix(diagonalChain_.getChainLatencySamples(sr));
    for (const auto& kv : pathChains_)
    {
        mix(kv.first.first);
        mix(kv.first.second);
        mix(kv.second != nullptr ? kv.second->getChainLatencySamples(sr) : 0);
    }
    return sig;
}

void Mcfx_mimoeqAudioProcessor::syncStaging()
{
    auto* st = latestState_;
    if (st == nullptr)
        return;

    // Parameter copies only (the designs were done when the model changed),
    // so the lock the audio thread try-locks is held briefly.
    const SpinLock::ScopedLockType sl(st->stagingLock);
    st->stagingDiag.syncParametersFrom(diagonalChain_);
    for (auto& kv : st->stagingPaths)
    {
        auto it = pathChains_.find(kv.first);
        if (it != pathChains_.end())
            kv.second->syncParametersFrom(*it->second);
    }
    st->stagingGen = modelGen_;
    st->stagingDirty.store(true, std::memory_order_release);
}

void Mcfx_mimoeqAudioProcessor::handleAsyncUpdate()
{
    flushAutomationToModel();
    if (rebuildQueued_.exchange(false, std::memory_order_acquire))
        rebuildProcessingChains();
}

void Mcfx_mimoeqAudioProcessor::requestParameterSync()
{
    const ScopedLock sl(modelLock_);
    syncStaging();

    // The lightweight sync copies parameters (incl. a band's enabled flag) to
    // the processing chains, but latency accounting and the compensation
    // delays are only worked out in rebuildProcessingChains(). Without this,
    // switching off an FIR band stopped its delay in the audio while the old
    // latency stayed reported, and the other channels stayed delayed to match.
    if (computeLatencySignature() != latencySignatureAtRebuild_.load(std::memory_order_acquire))
    {
        rebuildQueued_.store(true, std::memory_order_release);
        triggerAsyncUpdate();
    }
}

void Mcfx_mimoeqAudioProcessor::rebuildProcessingChains()
{
    const ScopedLock sl(modelLock_);

    // Host automation not yet in the model belongs in the state built below.
    applyPendingAutomationToModel();

    // Clean up garbage from previous swap (safe: called on GUI/host thread)
    delete garbageState_.exchange(nullptr, std::memory_order_acquire);

    latencySignatureAtRebuild_.store(computeLatencySignature(), std::memory_order_release);

    int numCh = getTotalNumInputChannels();
    auto* newState = new ProcessingState();
    newState->diagChannelMask = diagChannelMask_;

    // Build per-channel diagonal copies
    if (diagonalChain_.getNumBands() > 0)
    {
        var diagJson = diagonalChain_.toJson();
        for (int ch = 0; ch < numCh; ++ch)
        {
            auto* chChain = new EqChain();
            chChain->fromJson(diagJson, currentSampleRate_);
            chChain->prepare(currentSampleRate_, currentBlockSize_);
            newState->diagChannelChains.add(chChain);
        }
        newState->stagingDiag.fromJson(diagJson, currentSampleRate_);
        newState->stagingDiag.prepare(currentSampleRate_, currentBlockSize_);
    }

    // Build shared detectors for linked dynamic diagonal bands. Each drives the
    // matching band index of every (in-mask) channel copy with one offset.
    for (int b = 0; b < diagonalChain_.getNumBands(); ++b)
    {
        auto* band = diagonalChain_.getBand(b);
        if (band != nullptr && band->isDynamicActive() && band->getDynLinked()
            && band->supportsDynamic())
        {
            auto* det = new DynamicDetector();
            det->setBandIndex(b);
            det->prepare(currentSampleRate_, numCh, currentBlockSize_);
            det->setParams(band->getIIRSubType(), band->getFrequency(), band->getQ(),
                           band->getDynThresholdDB(), band->getDynRangeDB(),
                           band->getDynAttackMs(), band->getDynReleaseMs(), band->getDynAuto(),
                           band->getDynRatio(), band->getDynKneeDB(), band->isDynamicBroadband());
            newState->diagLinkedDyn.add(det);
        }
    }

    // Build per-path chain processing copies (including empty paths for passthrough)
    for (auto& kv : pathChains_)
    {
        auto* srcChain = kv.second;
        auto* copy = new EqChain();
        auto* staging = new EqChain();
        if (srcChain->getNumBands() > 0)
        {
            var pathJson = srcChain->toJson();
            copy->fromJson(pathJson, currentSampleRate_);
            staging->fromJson(pathJson, currentSampleRate_);
        }
        copy->prepare(currentSampleRate_, currentBlockSize_);
        staging->prepare(currentSampleRate_, currentBlockSize_);
        newState->ownedPathChains.add(copy);
        newState->pathChains[kv.first] = copy;
        newState->ownedStagingPaths.add(staging);
        newState->stagingPaths[kv.first] = staging;
    }

    // --- Latency accounting + cross-path compensation ---
    // Each chain's latency = convolver (FIR) + dynamic lookahead, summed serially.
    // Diagonal output is delayed by D_diag; a MIMO path contributes
    // (sourceLatency + pathLatency); each output channel is the max of its
    // contributions; the plugin aligns every output to G = the global max.
    const double sr = currentSampleRate_;
    auto inMask = [&](int ch1based)
    {
        return newState->diagChannelMask.empty()
            || newState->diagChannelMask.count(ch1based) > 0;
    };

    int D_diag = newState->diagChannelChains.isEmpty()
        ? 0 : newState->diagChannelChains[0]->getChainLatencySamples(sr);

    std::vector<int> channelLat((size_t) jmax(0, numCh), 0);
    std::vector<bool> isTarget((size_t) jmax(0, numCh), false);

    // MIMO-target channels: latency = max contribution; mark them.
    for (auto& kv : newState->pathChains)
    {
        int inCh1 = kv.first.first;
        int outCh = kv.first.second - 1;
        if (outCh < 0 || outCh >= numCh) continue;
        isTarget[(size_t) outCh] = true;
        int srcLat = inMask(inCh1) ? D_diag : 0;
        int pathTotal = srcLat + kv.second->getChainLatencySamples(sr);
        channelLat[(size_t) outCh] = jmax(channelLat[(size_t) outCh], pathTotal);
    }
    // Non-target channels: diagonal (if in mask) or passthrough.
    for (int ch = 0; ch < numCh; ++ch)
        if (! isTarget[(size_t) ch])
            channelLat[(size_t) ch] = inMask(ch + 1) ? D_diag : 0;

    int G = 0;
    for (int ch = 0; ch < numCh; ++ch)
        G = jmax(G, channelLat[(size_t) ch]);

    // Per-path compensation: align each contribution to its output channel's latency.
    for (auto& kv : newState->pathChains)
    {
        int inCh1 = kv.first.first;
        int outCh = kv.first.second - 1;
        if (outCh < 0 || outCh >= numCh) continue;
        int srcLat = inMask(inCh1) ? D_diag : 0;
        int pathTotal = srcLat + kv.second->getChainLatencySamples(sr);
        newState->pathComp[kv.first].prepare(jmax(0, channelLat[(size_t) outCh] - pathTotal));
    }
    // Per-output compensation: align every channel to G.
    newState->outComp.resize((size_t) jmax(0, numCh));
    for (int ch = 0; ch < numCh; ++ch)
        newState->outComp[(size_t) ch].prepare(jmax(0, G - channelLat[(size_t) ch]));

    // Linked detectors: delay detection by the upstream accumulated latency so the
    // shared offset aligns with each linked band's local signal (net lookahead = L_b).
    for (auto* det : newState->diagLinkedDyn)
    {
        int dBefore = newState->diagChannelChains.isEmpty()
            ? 0 : newState->diagChannelChains[0]->getAccumLatencyBeforeBand(det->getBandIndex(), sr);
        det->setDetectionDelaySamples(dBefore);
    }

    newState->globalLatency = G;
    if (G != lastReportedLatency_)
    {
        setLatencySamples(G);
        lastReportedLatency_ = G;
    }

    // The first block on this state runs one hand-over: it picks up host
    // automation that changed while the state was being built.
    newState->stagingGen = modelGen_;
    newState->stagingDirty.store(true, std::memory_order_release);
    latestState_ = newState;

    // Publish lock-free — audio thread will pick up on next buffer
    auto* oldPending = pendingState_.exchange(newState, std::memory_order_release);
    delete oldPending;  // discard unconsumed pending state (if any)
}

EqChain* Mcfx_mimoeqAudioProcessor::getChainForPath(int inCh, int outCh)
{
    auto it = pathChains_.find({inCh, outCh});
    if (it != pathChains_.end())
        return it->second;
    return nullptr;
}

EqChain* Mcfx_mimoeqAudioProcessor::getOrCreateChainForPath(int inCh, int outCh)
{
    const ScopedLock sl(modelLock_);
    auto it = pathChains_.find({inCh, outCh});
    if (it != pathChains_.end())
        return it->second;

    auto* chain = new EqChain();
    chain->prepare(currentSampleRate_, currentBlockSize_);
    ownedPathChains_.add(chain);
    pathChains_[{inCh, outCh}] = chain;
    return chain;
}

bool Mcfx_mimoeqAudioProcessor::removePathChain(int inCh, int outCh)
{
    const ScopedLock sl(modelLock_);
    auto it = pathChains_.find({inCh, outCh});
    if (it == pathChains_.end())
        return false;

    EqChain* chain = it->second;
    pathChains_.erase(it);
    ownedPathChains_.removeObject(chain, true);
    return true;
}

std::vector<PathKey> Mcfx_mimoeqAudioProcessor::getPathKeys() const
{
    std::vector<PathKey> keys;
    keys.reserve(pathChains_.size());
    for (auto& kv : pathChains_)
        keys.push_back(kv.first);
    return keys;
}

void Mcfx_mimoeqAudioProcessor::applyAutomatedParam(EqBand& band, int param, float value)
{
    // Freq/Q/gain only apply to the band types that use them.
    switch (param)
    {
        case 0: if (band.getType() == EqBandType::IIR) band.setFrequency(value); break;
        case 1: if (band.getType() == EqBandType::IIR) band.setQ(value); break;
        case 2: if (band.getType() == EqBandType::IIR || band.getType() == EqBandType::Gain)
                    band.setGainDB(value);
                break;
        case 3: band.setEnabled(value >= 0.5f); break;
        default: break;
    }
}

void Mcfx_mimoeqAudioProcessor::doParamSyncIfNeeded()
{
    auto* st = activeState_;
    if (st == nullptr)
        return;

    bool changed = false;

    // 1. Parameters handed over from the model (GUI edits, state restore).
    if (st->stagingDirty.load(std::memory_order_acquire))
    {
        const SpinLock::ScopedTryLockType sl(st->stagingLock);
        if (sl.isLocked())
        {
            st->stagingDirty.store(false, std::memory_order_release);

            for (auto* chain : st->diagChannelChains)
                chain->syncParametersFrom(st->stagingDiag);

            for (auto& kv : st->pathChains)
            {
                auto it = st->stagingPaths.find(kv.first);
                if (it != st->stagingPaths.end())
                    kv.second->syncParametersFrom(*it->second);
            }

            // A staged value can be older than host automation this thread
            // has already applied: put those back on top.
            for (int i = 0; i < kMimoEqNumAutomatedParams; ++i)
                if (st->stagingGen[(size_t) i] != autoGen_[(size_t) i].load(std::memory_order_acquire))
                    audioDirty_[(size_t) (i / 4)].fetch_or((uint8) (1 << (i % 4)), std::memory_order_release);

            changed = true;
        }
    }

    // 2. Host automation, straight from the parameter values.
    for (int b = 0; b < kMaxAutomatedBands; ++b)
    {
        if (audioDirty_[(size_t) b].load(std::memory_order_relaxed) == 0)
            continue;
        const uint8 bits = audioDirty_[(size_t) b].exchange(0, std::memory_order_acquire);
        if (st->diagChannelChains.isEmpty())
            continue;
        auto* first = st->diagChannelChains[0]->getBand(b);
        if (first == nullptr)
            continue;

        for (int p = 0; p < 4; ++p)
        {
            if ((bits & (1 << p)) == 0)
                continue;
            const float v = rawParams_[(size_t) (b * 4 + p)]->load(std::memory_order_relaxed);
            if (p == 3)
            {
                for (auto* chain : st->diagChannelChains)
                    if (auto* band = chain->getBand(b))
                        band->setEnabled(v >= 0.5f);
            }
            else
            {
                // Design once, then copy: some filter types are costly to design.
                applyAutomatedParam(*first, p, v);
                for (int ch = 1; ch < st->diagChannelChains.size(); ++ch)
                    if (auto* band = st->diagChannelChains[ch]->getBand(b))
                        band->syncParametersFrom(*first);
            }
        }
        changed = true;
    }

    // Refresh linked dynamic detector params (threshold/range/attack/release/
    // auto/freq/Q can all change via the lightweight sync path).
    if (changed && ! st->diagChannelChains.isEmpty())
    {
        for (auto* det : st->diagLinkedDyn)
        {
            auto* band = st->diagChannelChains[0]->getBand(det->getBandIndex());
            if (band != nullptr)
                det->setParams(band->getIIRSubType(), band->getFrequency(), band->getQ(),
                               band->getDynThresholdDB(), band->getDynRangeDB(),
                               band->getDynAttackMs(), band->getDynReleaseMs(),
                               band->getDynAuto(),
                               band->getDynRatio(), band->getDynKneeDB(),
                               band->isDynamicBroadband());
        }
    }
}

void Mcfx_mimoeqAudioProcessor::processBlock(AudioSampleBuffer& buffer, MidiBuffer&)
{
    // Lock-free state swap: pick up new processing state if available
    auto* pending = pendingState_.exchange(nullptr, std::memory_order_acquire);
    if (pending != nullptr)
    {
        // Stash old state for GUI thread to delete (can't allocate/free on audio thread)
        garbageState_.store(activeState_, std::memory_order_release);
        activeState_ = pending;
        // A parameter change landing between the rebuild's model snapshot and
        // this swap is not in the rebuilt copies. Each state therefore starts
        // with its hand-over flag set (see rebuildProcessingChains), so the
        // sync below catches it: host automation written right after
        // prepareToPlay must sound.
    }

    doParamSyncIfNeeded();

    if (activeState_ == nullptr)
        return;

    int numChannels = buffer.getNumChannels();
    int numSamples = buffer.getNumSamples();

    // Capture pre-processing spectrum
    bool analyzerOn = analyzerEnabled_.load(std::memory_order_relaxed);
    if (analyzerOn)
        inputAnalyzer_.pushBuffer(buffer, numSamples);
    // The spectrogram reads a constant-Q analysis of whichever side it shows;
    // feeding it costs a ring copy, and only while it is actually on screen.
    if (analyzerOn && editorSpectrogramOn && !editorSpectroPost)
        cqtAnalyzer_.push(buffer, numSamples, inputAnalyzer_.getAnalyzerChannel());

    auto& diagChains = activeState_->diagChannelChains;
    auto& diagMask = activeState_->diagChannelMask;
    auto& pathChains = activeState_->pathChains;
    bool hasAnyMimoPaths = !pathChains.empty();

    // Save raw input before diagonal processing.
    // MIMO paths whose input channel is NOT in the diagonal mask read
    // the unprocessed signal; those whose input IS in the mask read
    // the diagonal-processed result (serial: diagonal → MIMO).
    if (hasAnyMimoPaths)
    {
        for (int ch = 0; ch < numChannels; ++ch)
            inputSnapshot_.copyFrom(ch, 0, buffer.getReadPointer(ch), numSamples);
    }

    // Linked dynamic pre-pass: compute shared per-sample gain offsets from the raw
    // input across in-mask channels, then point each in-mask channel copy's matching
    // band at the shared offset buffer. Must run before Step 1 (buffer still raw).
    if (!activeState_->diagLinkedDyn.isEmpty())
    {
        for (auto* det : activeState_->diagLinkedDyn)
        {
            det->computeOffsets(buffer, diagMask, numSamples);
            const int b = det->getBandIndex();
            const float* off = det->offsets();
            for (int ch = 0; ch < numChannels && ch < (int)diagChains.size(); ++ch)
            {
                bool diagActive = diagMask.empty() || diagMask.count(ch + 1) > 0;
                if (!diagActive) continue;
                if (auto* band = diagChains[ch]->getBand(b))
                    band->setExternalDynOffset(off);
            }
        }
    }

    // Step 1: Apply diagonal chain to channels in mask.
    // Channels not in the mask are left untouched (not muted) — MIMO
    // paths may still route them.
    for (int ch = 0; ch < numChannels; ++ch)
    {
        bool diagActive = diagMask.empty() || diagMask.count(ch + 1) > 0;
        if (diagActive && ch < (int)diagChains.size())
            diagChains[ch]->processBlock(buffer.getWritePointer(ch), numSamples);
    }

    // Step 2: Apply per-path MIMO chains (serial after diagonal).
    // Each MIMO path reads from:
    //   - diagonal output if the input channel had diagonal active
    //   - raw input otherwise
    // MIMO output replaces (not adds to) the affected output channels.
    if (hasAnyMimoPaths)
    {
        workBuffer_.clear();

        std::fill(mimoOutputMask_.begin(), mimoOutputMask_.begin() + numChannels, false);

        for (auto& kv : pathChains)
        {
            int inCh = kv.first.first - 1;  // 1-based to 0-based
            int outCh = kv.first.second - 1;
            auto* chain = kv.second;

            if (inCh < 0 || inCh >= numChannels || outCh < 0 || outCh >= numChannels)
                continue;

            mimoOutputMask_[outCh] = true;

            // Pick source: diagonal output (buffer) or raw input (snapshot)
            bool inChDiagActive = diagMask.empty() || diagMask.count(inCh + 1) > 0;
            const float* source = inChDiagActive
                ? buffer.getReadPointer(inCh)
                : inputSnapshot_.getReadPointer(inCh);

            tempBuffer_.copyFrom(0, 0, source, numSamples);
            if (chain->getNumBands() > 0)
                chain->processBlock(tempBuffer_.getWritePointer(0), numSamples);

            // Align this path's contribution to its output channel's latency.
            auto pcIt = activeState_->pathComp.find(kv.first);
            if (pcIt != activeState_->pathComp.end())
                pcIt->second.processBlock(tempBuffer_.getWritePointer(0), numSamples);

            workBuffer_.addFrom(outCh, 0, tempBuffer_.getReadPointer(0), numSamples);
        }

        // Replace output channels that have MIMO paths targeting them
        for (int ch = 0; ch < numChannels; ++ch)
            if (mimoOutputMask_[ch])
                buffer.copyFrom(ch, 0, workBuffer_.getReadPointer(ch), numSamples);
    }

    // Per-output latency compensation: delay each channel so all outputs (diagonal,
    // MIMO targets, passthrough) land at the single reported plugin latency G.
    if (activeState_->globalLatency > 0)
        for (int ch = 0; ch < numChannels && ch < (int)activeState_->outComp.size(); ++ch)
            activeState_->outComp[(size_t)ch].processBlock(buffer.getWritePointer(ch), numSamples);

    // Capture post-processing spectrum
    if (analyzerOn)
        outputAnalyzer_.pushBuffer(buffer, numSamples);
    if (analyzerOn && editorSpectrogramOn && editorSpectroPost)
        cqtAnalyzer_.push(buffer, numSamples, outputAnalyzer_.getAnalyzerChannel());

    // ---- Publish diagonal dynamic offsets for GUI metering (lock-free) ----
    // Reads only audio-thread-owned processing copies (never the GUI-mutable model),
    // writing into the diagDynMeter_ atomics that the GUI polls. A representative
    // (first in-mask) channel copy carries the offset for both linked and
    // independent bands.
    int repCh = -1;
    for (int ch = 0; ch < numChannels && ch < (int)diagChains.size(); ++ch)
        if (diagMask.empty() || diagMask.count(ch + 1) > 0) { repCh = ch; break; }

    for (int b = 0; b < kMaxAutomatedBands; ++b)
    {
        float off = 0.f;
        if (repCh >= 0)
            if (auto* cb = diagChains[repCh]->getBand(b))
                if (cb->isDynamicActive())
                    off = cb->getLastDynOffsetDB();
        diagDynMeter_[(size_t)b].store(off, std::memory_order_relaxed);
    }
}

AudioProcessorEditor* Mcfx_mimoeqAudioProcessor::createEditor()
{
    return new Mcfx_mimoeqAudioProcessorEditor(this);
}

void Mcfx_mimoeqAudioProcessor::getStateInformation(MemoryBlock& destData)
{
    // Host automation the model has not caught up with belongs in the state.
    flushAutomationToModel();
    const ScopedLock sl(modelLock_);

    auto* root = new DynamicObject();
    root->setProperty("sample_rate", currentSampleRate_);

    Array<var> sosArray;

    // Diagonal bands
    for (int i = 0; i < diagonalChain_.getNumBands(); ++i)
        sosArray.add(diagonalChain_.getBand(i)->toJson());

    // Per-path bands
    for (auto& kv : pathChains_)
    {
        auto* chain = kv.second;
        for (int i = 0; i < chain->getNumBands(); ++i)
        {
            auto* band = chain->getBand(i);
            band->setDiagonal(false);
            band->setInputChannel(kv.first.first);
            band->setOutputChannel(kv.first.second);
            sosArray.add(band->toJson());
        }
    }

    root->setProperty("sos", sosArray);

    // Diagonal channel mask (omit if empty = all channels)
    if (!diagChannelMask_.empty())
    {
        Array<var> maskArray;
        for (int ch : diagChannelMask_)
            maskArray.add(ch);
        root->setProperty("diag_channels", maskArray);
    }

    // Editor view state — only the bits worth round-tripping with the host.
    if (editorPhaseOn)
        root->setProperty("editor_phase_on", true);
    if (editorSpectrogramOn)
        root->setProperty("editor_spectrogram_on", true);
    if (editorSpectroPost)
        root->setProperty("editor_spectro_post", true);
    if (editorSpectroSpanSec != 10.f)
        root->setProperty("editor_spectro_span_s", editorSpectroSpanSec);

    String jsonStr = JSON::toString(var(root));
    destData.append(jsonStr.toRawUTF8(), jsonStr.getNumBytesAsUTF8());
}

void Mcfx_mimoeqAudioProcessor::setStateInformation(const void* data, int sizeInBytes)
{
    String jsonStr = String::createStringFromData(data, sizeInBytes);
    var parsed = JSON::parse(jsonStr);

    if (!parsed.isObject())
        return;

    double sr = parsed.getProperty("sample_rate", currentSampleRate_);
    var sos = parsed["sos"];

    if (!sos.isArray())
        return;

    {
    const ScopedLock sl(modelLock_);

    // Diagonal channel mask
    diagChannelMask_.clear();
    var diagCh = parsed["diag_channels"];
    if (diagCh.isArray())
        for (int i = 0; i < diagCh.size(); ++i)
            diagChannelMask_.insert((int)diagCh[i]);

    // Editor view state
    editorPhaseOn = (bool) parsed.getProperty("editor_phase_on", false);
    editorSpectrogramOn = (bool) parsed.getProperty("editor_spectrogram_on", false);
    editorSpectroPost = (bool) parsed.getProperty("editor_spectro_post", false);
    editorSpectroSpanSec = (float) (double) parsed.getProperty("editor_spectro_span_s", 10.0);

    // Clear model
    diagonalChain_.fromJson(var(Array<var>()), sr);
    pathChains_.clear();
    ownedPathChains_.clear();

    // Separate bands into diagonal and per-path groups
    Array<var> diagBands;
    std::map<PathKey, Array<var>> pathBandMap;

    for (int i = 0; i < sos.size(); ++i)
    {
        auto bandJson = sos[i];
        bool isDiag = bandJson.hasProperty("diagonal") && (bool)bandJson["diagonal"];

        if (isDiag)
        {
            diagBands.add(bandJson);
        }
        else
        {
            int inCh = (int)bandJson.getProperty("input_channel", 1);
            int outCh = (int)bandJson.getProperty("output_channel", 1);
            pathBandMap[{inCh, outCh}].add(bandJson);
        }
    }

    // Rebuild model
    diagonalChain_.fromJson(var(diagBands), sr);
    diagonalChain_.prepare(currentSampleRate_, currentBlockSize_);

    for (auto& kv : pathBandMap)
    {
        auto* chain = getOrCreateChainForPath(kv.first.first, kv.first.second);
        chain->fromJson(var(kv.second), sr);
        chain->prepare(currentSampleRate_, currentBlockSize_);
    }

    // The loaded state wins over host automation that was still on its way
    // to the old model.
    for (int b = 0; b < kMaxAutomatedBands; ++b)
    {
        modelDirty_[(size_t) b].store(0, std::memory_order_release);
        audioDirty_[(size_t) b].store(0, std::memory_order_release);
    }
    for (int i = 0; i < kMimoEqNumAutomatedParams; ++i)
        modelGen_[(size_t) i] = autoGen_[(size_t) i].load(std::memory_order_acquire);

    // Build and publish new processing state (lock-free)
    rebuildProcessingChains();
    }   // modelLock_ released: the APVTS must not be called with it held

    syncModelToAPVTS();
    // The EqBand objects were just replaced. Tell the editor synchronously when
    // possible, so no queued UI callback (e.g. an async ComboBox change) can
    // reach the band editor while it still points at a freed band.
    if (MessageManager::existsAndIsCurrentThread())
        sendSynchronousChangeMessage();
    else
        sendChangeMessage();
}

bool Mcfx_mimoeqAudioProcessor::loadConfigFromFile(const File& file)
{
    String content = file.loadFileAsString();
    auto data = content.toRawUTF8();
    setStateInformation(data, (int)content.getNumBytesAsUTF8());
    return true;
}

bool Mcfx_mimoeqAudioProcessor::saveConfigToFile(const File& file)
{
    MemoryBlock mb;
    getStateInformation(mb);
    String jsonStr = String::createStringFromData(mb.getData(), (int)mb.getSize());
    return file.replaceWithText(jsonStr);
}

// --- Undo / Redo ---

String Mcfx_mimoeqAudioProcessor::captureState()
{
    MemoryBlock mb;
    getStateInformation(mb);
    return String::createStringFromData(mb.getData(), (int)mb.getSize());
}

// --- Click-free undo/redo helpers ---

/** Returns true when the target state differs from the current model only
    in diagonal-chain parameter values (freq/Q/gain/enabled) — no structural
    changes (band count, type, subtype, order, routing, raw-coeff mode). */
static bool bandStructureMatchesJson(const EqBand* band, const var& json)
{
    // Raw-coefficient IIR band?
    bool targetRaw = json.hasProperty("coefficients") && !json.hasProperty("parameters");
    if (targetRaw != band->hasRawCoefficients())
        return false;
    if (targetRaw)
        return band->getType() == EqBandType::IIR; // raw coeff structure matches if both raw IIR

    var params = json["parameters"];
    if (!params.isObject())
        return false;

    // Dynamic on/off and link mode are structural (they change the detector set /
    // the linked-detector list), so a difference there forces a full rebuild.
    {
        var dyn = params["dynamic"];
        bool targetActive = dyn.isObject() && (bool)dyn.getProperty("active", true);
        bool targetLinked = dyn.isObject() ? (bool)dyn.getProperty("linked", true) : true;
        float targetLA = dyn.isObject() ? (float)dyn.getProperty("lookahead_ms", 0.0) : 0.f;
        if (targetActive != band->isDynamicActive())
            return false;
        if (targetActive && targetLinked != band->getDynLinked())
            return false;
        if (targetActive && targetLA != band->getDynLookaheadMs())
            return false;
    }

    String typeStr = params.getProperty("type", "").toString();

    // Map type string → EqBandType + IIRSubType
    if (typeStr == "fir")
    {
        // FIR changes always require a full rebuild (convolver reconfiguration)
        return false;
    }
    if (typeStr == "gain")
        return band->getType() == EqBandType::Gain;
    if (typeStr == "delay")
    {
        if (band->getType() != EqBandType::Delay) return false;
        // Delay sample count is structural (buffer resize)
        int targetSamples = (int)params.getProperty("delay_samples", 0);
        return targetSamples == band->getDelaySamples();
    }

    // IIR subtypes
    if (band->getType() != EqBandType::IIR) return false;

    // Map string to IIRSubType
    IIRSubType targetSub = IIRSubType::Peak; // default
    if      (typeStr == "peak")           targetSub = IIRSubType::Peak;
    else if (typeStr == "low_pass")       targetSub = IIRSubType::LowPass;
    else if (typeStr == "high_pass")      targetSub = IIRSubType::HighPass;
    else if (typeStr == "band_pass")      targetSub = IIRSubType::BandPass;
    else if (typeStr == "notch")          targetSub = IIRSubType::Notch;
    else if (typeStr == "all_pass")       targetSub = IIRSubType::AllPass;
    else if (typeStr == "low_shelf")      targetSub = IIRSubType::LowShelf;
    else if (typeStr == "high_shelf")     targetSub = IIRSubType::HighShelf;
    else if (typeStr == "butterworth_lp") targetSub = IIRSubType::ButterworthLP;
    else if (typeStr == "butterworth_hp") targetSub = IIRSubType::ButterworthHP;
    else if (typeStr == "crossover_lp")   targetSub = IIRSubType::CrossoverLP;
    else if (typeStr == "crossover_hp")   targetSub = IIRSubType::CrossoverHP;
    else if (typeStr == "crossover_ap")   targetSub = IIRSubType::CrossoverAP;
    else if (typeStr == "chebyshev1_lp")  targetSub = IIRSubType::Chebyshev1LP;
    else if (typeStr == "chebyshev1_hp")  targetSub = IIRSubType::Chebyshev1HP;
    else if (typeStr == "chebyshev2_lp")  targetSub = IIRSubType::Chebyshev2LP;
    else if (typeStr == "chebyshev2_hp")  targetSub = IIRSubType::Chebyshev2HP;
    else if (typeStr == "elliptic_lp")    targetSub = IIRSubType::EllipticLP;
    else if (typeStr == "elliptic_hp")    targetSub = IIRSubType::EllipticHP;
    else if (typeStr == "bessel_lp")      targetSub = IIRSubType::BesselLP;
    else if (typeStr == "bessel_hp")      targetSub = IIRSubType::BesselHP;
    else return false; // unknown type

    if (targetSub != band->getIIRSubType()) return false;

    // Butterworth/crossover order is structural (cascade section count)
    if (targetSub == IIRSubType::ButterworthLP || targetSub == IIRSubType::ButterworthHP)
    {
        int targetOrder = (int)params.getProperty("order", 2);
        if (targetOrder != band->getButterworthOrder()) return false;
    }
    else if (targetSub == IIRSubType::CrossoverLP || targetSub == IIRSubType::CrossoverHP
             || targetSub == IIRSubType::CrossoverAP)
    {
        int targetOrder = (int)params.getProperty("order", 4);
        if (targetOrder != band->getCrossoverOrder()) return false;
    }
    else if (targetSub == IIRSubType::Chebyshev1LP || targetSub == IIRSubType::Chebyshev1HP
          || targetSub == IIRSubType::Chebyshev2LP || targetSub == IIRSubType::Chebyshev2HP
          || targetSub == IIRSubType::EllipticLP   || targetSub == IIRSubType::EllipticHP
          || targetSub == IIRSubType::BesselLP     || targetSub == IIRSubType::BesselHP)
    {
        // Order changes the section count → structural; ripple changes the
        // coefficients only → can sync.
        int targetOrder = (int)params.getProperty("order", 4);
        if (targetOrder != band->getAnalogOrder()) return false;
    }

    return true;
}

bool Mcfx_mimoeqAudioProcessor::canSyncRestore(const String& targetState) const
{
    var parsed = JSON::parse(targetState);
    if (!parsed.isObject()) return false;

    // Check if diagonal channel mask changed (structural — needs rebuild)
    std::set<int> targetMask;
    var diagCh = parsed["diag_channels"];
    if (diagCh.isArray())
        for (int i = 0; i < diagCh.size(); ++i)
            targetMask.insert((int)diagCh[i]);
    if (targetMask != diagChannelMask_)
        return false;

    var sos = parsed["sos"];
    if (!sos.isArray()) return false;

    // Separate target bands into diagonal and path groups
    Array<var> diagBands;
    bool hasPathBands = false;

    for (int i = 0; i < sos.size(); ++i)
    {
        auto bandJson = sos[i];
        bool isDiag = bandJson.hasProperty("diagonal") && (bool)bandJson["diagonal"];
        if (isDiag)
            diagBands.add(bandJson);
        else
            hasPathBands = true;
    }

    // If target or current model has path chains → full rebuild (simplification)
    if (hasPathBands || !pathChains_.empty())
        return false;

    // Diagonal band count must match
    if (diagBands.size() != diagonalChain_.getNumBands())
        return false;

    // Each band must be structurally identical
    for (int i = 0; i < diagBands.size(); ++i)
    {
        if (!bandStructureMatchesJson(diagonalChain_.getBand(i), diagBands[i]))
            return false;
    }

    return true;
}

void Mcfx_mimoeqAudioProcessor::syncRestoreState(const String& targetState)
{
    var parsed = JSON::parse(targetState);
    var sos = parsed["sos"];

    // Collect diagonal bands (we already verified structure matches)
    Array<var> diagBands;
    for (int i = 0; i < sos.size(); ++i)
    {
        auto bandJson = sos[i];
        if (bandJson.hasProperty("diagonal") && (bool)bandJson["diagonal"])
            diagBands.add(bandJson);
    }

    // Apply parameter-only changes to the model diagonal chain
    for (int i = 0; i < diagBands.size(); ++i)
    {
        auto* band = diagonalChain_.getBand(i);
        auto bandJson = diagBands[i];
        var params = bandJson["parameters"];

        if (params.isObject())
        {
            if (params.hasProperty("f_Hz"))
                band->setFrequency((float)params["f_Hz"]);
            if (params.hasProperty("Q"))
                band->setQ((float)params["Q"]);

            // Gain band: handle dB vs linear mode
            if (params.hasProperty("gain_linear"))
            {
                band->setUseLinearGain(true);
                band->setLinearGain((float)(double)params["gain_linear"]);
            }
            else
            {
                if (band->getType() == EqBandType::Gain)
                    band->setUseLinearGain(false);
                if (params.hasProperty("gain_db"))
                    band->setGainDB((float)params["gain_db"]);
                if (params.hasProperty("invert"))
                    band->setInvertGain((bool)params["invert"]);
                else if (band->getType() == EqBandType::Gain)
                    band->setInvertGain(false);
            }

            // Dynamic continuous params (active/linked are structural — handled by
            // the rebuild path, so they never reach here).
            var dyn = params["dynamic"];
            if (dyn.isObject())
            {
                if (dyn.hasProperty("threshold_db")) band->setDynThresholdDB((float)dyn["threshold_db"]);
                if (dyn.hasProperty("range_db"))     band->setDynRangeDB((float)dyn["range_db"]);
                if (dyn.hasProperty("attack_ms"))    band->setDynAttackMs((float)dyn["attack_ms"]);
                if (dyn.hasProperty("release_ms"))   band->setDynReleaseMs((float)dyn["release_ms"]);
                band->setDynAuto((bool)dyn.getProperty("auto", false));
            }
        }

        // enabled: absent means true, explicit false means disabled
        bool enabled = !(bandJson.hasProperty("enabled") && !(bool)bandJson["enabled"]);
        band->setEnabled(enabled);
    }

    // Lightweight sync: audio thread will pick up parameter changes via SmoothedValue
    requestParameterSync();
    syncModelToAPVTS();
    sendChangeMessage();
}

void Mcfx_mimoeqAudioProcessor::restoreState(const String& s)
{
    if (canSyncRestore(s))
        syncRestoreState(s);
    else
    {
        auto data = s.toRawUTF8();
        setStateInformation(data, (int)s.getNumBytesAsUTF8());
    }
}

void Mcfx_mimoeqAudioProcessor::pushUndoState()
{
    undoStack_.push_back(captureState());
    if ((int)undoStack_.size() > kMaxUndoSteps)
        undoStack_.erase(undoStack_.begin());
    redoStack_.clear();
}

bool Mcfx_mimoeqAudioProcessor::undo()
{
    if (undoStack_.empty())
        return false;
    redoStack_.push_back(captureState());
    String state = undoStack_.back();
    undoStack_.pop_back();
    restoreState(state);
    return true;
}

bool Mcfx_mimoeqAudioProcessor::redo()
{
    if (redoStack_.empty())
        return false;
    undoStack_.push_back(captureState());
    String state = redoStack_.back();
    redoStack_.pop_back();
    restoreState(state);
    return true;
}

// --- APVTS Parameter Automation ---

AudioProcessorValueTreeState::ParameterLayout Mcfx_mimoeqAudioProcessor::createParameters()
{
    AudioProcessorValueTreeState::ParameterLayout layout;

    for (int i = 1; i <= kMaxAutomatedBands; ++i)
    {
        String prefix = "B" + String(i).paddedLeft('0', 2) + "_";
        String name = "Band " + String(i) + " ";

        layout.add(std::make_unique<AudioParameterFloat>(
            ParameterID { prefix + "Freq", 1 },
            name + "Freq",
            NormalisableRange<float>(20.f, 20000.f, 0.f, 0.3f),
            1000.f));

        layout.add(std::make_unique<AudioParameterFloat>(
            ParameterID { prefix + "Q", 1 },
            name + "Q",
            NormalisableRange<float>(0.1f, 20.f, 0.f, 0.4f),
            0.707f));

        layout.add(std::make_unique<AudioParameterFloat>(
            ParameterID { prefix + "Gain", 1 },
            name + "Gain",
            NormalisableRange<float>(-24.f, 24.f, 0.01f),
            0.f));

        layout.add(std::make_unique<AudioParameterBool>(
            ParameterID { prefix + "Enable", 1 },
            name + "Enable",
            true));
    }

    return layout;
}

// Set while this thread is pushing the model into the APVTS, so the
// resulting parameterChanged() calls are not taken for host automation.
static thread_local bool tlUpdatingFromModel = false;

void Mcfx_mimoeqAudioProcessor::parameterChanged(const String& parameterID, float)
{
    // Called on whichever thread the host sets the parameter from, the audio
    // thread included, with APVTS locks held: only atomics are touched here.
    if (tlUpdatingFromModel)
        return;

    // Parse parameter ID: "B01_Freq" -> band index 0, param "Freq"
    if (parameterID.length() < 5 || parameterID[0] != 'B')
        return;

    const auto digit = [&parameterID](int pos) { return (int) parameterID[pos] - (int) '0'; };
    const int bandIdx = digit(1) * 10 + digit(2) - 1;   // 0-based
    if (bandIdx < 0 || bandIdx >= kMaxAutomatedBands)
        return;

    int param = -1;
    switch ((char) parameterID[4])
    {
        case 'F': param = 0; break;
        case 'Q': param = 1; break;
        case 'G': param = 2; break;
        case 'E': param = 3; break;
        default:  return;
    }

    const uint8 bit = (uint8) (1 << param);
    autoGen_[(size_t) (bandIdx * 4 + param)].fetch_add(1, std::memory_order_acq_rel);
    audioDirty_[(size_t) bandIdx].fetch_or(bit, std::memory_order_release);
    modelDirty_[(size_t) bandIdx].fetch_or(bit, std::memory_order_release);

    // The model (what the editor shows and what gets saved) follows on the
    // message thread; at once if that is where we are.
    if (MessageManager::existsAndIsCurrentThread())
        flushAutomationToModel();
    else
        triggerAsyncUpdate();
}

bool Mcfx_mimoeqAudioProcessor::applyPendingAutomationToModel()
{
    bool applied = false;
    for (int b = 0; b < kMaxAutomatedBands; ++b)
    {
        if (modelDirty_[(size_t) b].load(std::memory_order_relaxed) == 0)
            continue;
        const uint8 bits = modelDirty_[(size_t) b].exchange(0, std::memory_order_acquire);
        auto* band = diagonalChain_.getBand(b);

        for (int p = 0; p < 4; ++p)
        {
            if ((bits & (1 << p)) == 0)
                continue;
            const size_t idx = (size_t) (b * 4 + p);
            // Generation before value: if the parameter changes again in
            // between, the generation recorded here is stale and the audio
            // thread re-applies the newer value over the staged one.
            const uint32 gen = autoGen_[idx].load(std::memory_order_acquire);
            const float v = rawParams_[idx]->load(std::memory_order_relaxed);
            if (band != nullptr)
                applyAutomatedParam(*band, p, v);
            modelGen_[idx] = gen;
            applied = true;
        }
    }
    return applied;
}

void Mcfx_mimoeqAudioProcessor::flushAutomationToModel()
{
    {
        const ScopedLock sl(modelLock_);
        if (! applyPendingAutomationToModel())
            return;

        // Latency accounting and the compensation delays are only worked out
        // in a full rebuild (an FIR or lookahead band switched on or off).
        if (computeLatencySignature() != latencySignatureAtRebuild_.load(std::memory_order_acquire))
            rebuildProcessingChains();
        else
            syncStaging();
    }
    sendChangeMessage();
}

void Mcfx_mimoeqAudioProcessor::syncModelToAPVTS()
{
    tlUpdatingFromModel = true;

    int numBands = diagonalChain_.getNumBands();
    for (int i = 0; i < kMaxAutomatedBands; ++i)
    {
        String prefix = "B" + String(i + 1).paddedLeft('0', 2) + "_";

        if (i < numBands)
        {
            auto* band = diagonalChain_.getBand(i);
            if (auto* p = apvts.getParameter(prefix + "Freq"))
                p->setValueNotifyingHost(p->convertTo0to1(band->getFrequency()));
            if (auto* p = apvts.getParameter(prefix + "Q"))
                p->setValueNotifyingHost(p->convertTo0to1(band->getQ()));
            if (auto* p = apvts.getParameter(prefix + "Gain"))
                p->setValueNotifyingHost(p->convertTo0to1(band->getGainDB()));
            if (auto* p = apvts.getParameter(prefix + "Enable"))
                p->setValueNotifyingHost(band->isEnabled() ? 1.f : 0.f);
        }
        else
        {
            // Reset unused slots to defaults so host doesn't show stale values
            if (auto* p = apvts.getParameter(prefix + "Freq"))
                p->setValueNotifyingHost(p->convertTo0to1(1000.f));
            if (auto* p = apvts.getParameter(prefix + "Q"))
                p->setValueNotifyingHost(p->convertTo0to1(0.707f));
            if (auto* p = apvts.getParameter(prefix + "Gain"))
                p->setValueNotifyingHost(p->convertTo0to1(0.f));
            if (auto* p = apvts.getParameter(prefix + "Enable"))
                p->setValueNotifyingHost(1.f);
        }
    }

    tlUpdatingFromModel = false;
}

AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new Mcfx_mimoeqAudioProcessor();
}
