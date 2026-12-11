/*
 *  OuroborosModules
 *  Copyright (C) 2026 Chronos "phantombeta" Ouroboros
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 3 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "PulsarEngine.hpp"

#include "../JsonUtils.hpp"
#include "../Math.hpp"
#include "../SampleChannel.hpp"
#include "../DSP/Waveshapers.hpp"

#include <AudioFile.h>

namespace OuroborosModules::Modules::Pulsar {
    /*
     * Signal manipulation
     */
    template<typename T>
    [[using gnu: always_inline, hot]]
    inline T softClip (T sample) {
        auto sign = rack::simd::sgn (sample);
        auto shaped = DSP::Waveshapers::softClipApprox (sample - sign) + sign;
        return rack::simd::ifelse (rack::simd::abs (sample) > 1, shaped, sample);
    }

    /*
     * Wavetables
     */
    static std::weak_ptr<PulsarWavetables> wavetablesList = { };

    void loadWavetable (std::string path, DSP::Wavetable& table, bool removeDC) {
        table = { };

        // Get the absolute path
        auto absPath = rack::asset::plugin (pluginInstance, path);

        // Load the audio file
        std::shared_ptr<Audio::AudioSample> sample;
        auto loadResult = Audio::AudioSample::load (absPath, -1, sample);

        if (loadResult != Audio::AudioSample::LoadStatus::Success) {
            LOG_WARN (FMT_STRING ("Error loading Pulsar wavetable: {}"), getErrorMessage (loadResult, path));
            return;
        }

        // Validate and calculate info
        if (sample->getChannelCount () != 1) {
            LOG_WARN (FMT_STRING ("Error loading Pulsar wavetable \"{}\": File is not mono."), path);
            return;
        }

        auto& rawBuffer = sample->getRawBuffer ();
        if ((rawBuffer.getSampleCount () % WavetableLength) != 0) {
            LOG_WARN (FMT_STRING ("Error loading Pulsar wavetable \"{}\": Sample count is not a multiple of {}."),
                path, WavetableLength);
            return;
        }

        auto frameCount = rawBuffer.getSampleCount () / WavetableLength;
        table.setSamples (rawBuffer.getSamples ().data (), WavetableLength, frameCount, 50000, removeDC);
    }

    std::shared_ptr<PulsarWavetables> getWavetables () {
        if (auto wavetables = wavetablesList.lock ())
            return wavetables;

        auto wavetables = std::make_shared<PulsarWavetables> ();
        // Waves
        loadWavetable ("res/wavetables/PulsarSine.wav",     wavetables->waves [0], true);
        loadWavetable ("res/wavetables/PulsarTriangle.wav", wavetables->waves [1], true);
        loadWavetable ("res/wavetables/PulsarSaw.wav",      wavetables->waves [2], true);
        loadWavetable ("res/wavetables/PulsarSquare.wav",   wavetables->waves [3], true);
        // Last wave shape is "noise", for simplicitly we just make it an empty wavetable
        float emptySamples [WavetableLength] = { };
        wavetables->waves [4].setSamples (emptySamples, WavetableLength, 1, 1);

        // Windows
        loadWavetable ("res/wavetables/PulsarWindowCosine.wav", wavetables->windows [0], false);
        loadWavetable ("res/wavetables/PulsarWindowLinear.wav", wavetables->windows [1], false);
        loadWavetable ("res/wavetables/PulsarWindowExp.wav",    wavetables->windows [2], false);
        loadWavetable ("res/wavetables/PulsarWindowLog.wav",    wavetables->windows [3], false);

        wavetablesList = wavetables;
        return wavetables;
    }

    [[using gnu: always_inline, hot]]
    static inline uint32_t calcOctave (const DSP::Wavetable& wavetable, float phaseIncrement, bool oversampled) {
        auto value = wavetable.calculateOctave (phaseIncrement);
        return static_cast<uint32_t> (oversampled ? std::floor (value) : std::ceil (value));
    }

    /*
     * MinBLEP
     */
    [[using gnu: always_inline, hot]]
    static inline const DSP::MinBlep<MinBlep_Crossings, MinBlep_Oversamples>& getMinBlep () {
        static DSP::MinBlep<MinBlep_Crossings, MinBlep_Oversamples> minBlep;
        return minBlep;
    }

    /*
     * Edge factor
     */
    template<typename T>
    [[using gnu: always_inline, hot]]
    static inline T edgeWindow (T x) {
        auto x2 = x * x;

        return rack::simd::ifelse (
            x <= .5f,
            6.f * (x - 1.f) * x2 + 1.f,
            2.f * rack::simd::pow (1 - x, 3)
        );
    }

    [[using gnu: always_inline, hot]]
    static inline constexpr float calculateMaxEdgeFrequency (float sampleRate) {
        return sampleRate * .5f - .01f;
    }

    /*
     * PulsarMaskingData
     */
    json_t* PulsarMaskingData::dataToJson () const {
        auto rootJ = json_object ();

        json_object_set_new_auto (rootJ, "mode", mode);
        switch (mode) {
            case PulsarMaskingMode::Burst:
                json_object_set_new_auto (rootJ, "burstCount", burstData.burstCount);
                json_object_set_new_auto (rootJ, "restCount", burstData.restCount);

                json_object_set_new_auto (rootJ, "curCount", burstData.curCount);
                json_object_set_new_auto (rootJ, "isRest", burstData.isRest);

                break;

            case PulsarMaskingMode::Stochastic:
                json_object_set_new_auto (rootJ, "restProbability", stochasticData.restProbability);
                json_object_set_new_auto (rootJ, "skipProbability", stochasticData.skipProbability);
                break;

            default: break;
        }

        return rootJ;
    }

    bool PulsarMaskingData::dataFromJson (json_t* rootJ) {
        if (!json_is_object (rootJ))
            return false;

        if (!json_object_try_get_auto (rootJ, "mode", mode))
            mode = PulsarMaskingMode::Invalid;

        auto modeInvalid = false;
        switch (mode) {
            case PulsarMaskingMode::Burst:
                modeInvalid |= !json_object_try_get_auto (rootJ, "burstCount", burstData.burstCount);
                modeInvalid |= !json_object_try_get_auto (rootJ, "restCount", burstData.restCount);

                modeInvalid |= !json_object_try_get_auto (rootJ, "curCount", burstData.curCount);
                modeInvalid |= !json_object_try_get_auto (rootJ, "isRest", burstData.isRest);

                break;

            case PulsarMaskingMode::Stochastic:
                modeInvalid |= !json_object_try_get_auto (rootJ, "restProbability", stochasticData.restProbability);
                modeInvalid |= !json_object_try_get_auto (rootJ, "skipProbability", stochasticData.skipProbability);
                break;

            default: break;
        }

        // Ensure the struct is valid
        if (mode == PulsarMaskingMode::Invalid || modeInvalid)
            setBurstMode ();

        return true;
    }

    void PulsarMaskingData::setBurstMode () {
        if (mode == PulsarMaskingMode::Burst)
            return;

        mode = PulsarMaskingMode::Burst;

        // Parameters
        std::fill_n (burstData.burstCount, Constants::MaxPolyphony, 0u);
        std::fill_n (burstData.restCount, Constants::MaxPolyphony, 0u);

        // State
        std::fill_n (burstData.curCount, Constants::MaxPolyphony, 0u);
        std::fill_n (burstData.isRest, Constants::MaxPolyphony, false);
    }

    void PulsarMaskingData::setStochasticMode () {
        if (mode == PulsarMaskingMode::Stochastic)
            return;

        mode = PulsarMaskingMode::Stochastic;

        // Parameters
        std::fill_n (stochasticData.restProbability, Constants::MaxPolyphony, 0.f);
        std::fill_n (stochasticData.skipProbability, Constants::MaxPolyphony, 0.f);
    }

    inline void PulsarMaskingData::setBurst (uint32_t firstChannel, VectorI burstCount, VectorI restCount) {
        burstCount.store (burstData.burstCount + firstChannel);
        restCount.store (burstData.restCount + firstChannel);
    }

    inline void PulsarMaskingData::setStochastic (uint32_t firstChannel, float_4 restProb, float_4 noneProb) {
        restProb.store (stochasticData.restProbability + firstChannel);
        noneProb.store (stochasticData.skipProbability + firstChannel);
    }

    [[using gnu: always_inline, hot]]
    inline PulsarMask PulsarMaskingData::process (uint32_t channel) {
        switch (mode) {
            case PulsarMaskingMode::Burst: {
                auto isRest = burstData.isRest [channel];
                auto curCount = burstData.curCount [channel];

                auto maxCount = (isRest ? burstData.restCount [channel] : burstData.burstCount [channel]);

                isRest ^= (maxCount == 0);

                auto ret = isRest ? PulsarMask::Rest : PulsarMask::Pulse;
                curCount++;
                if (curCount >= maxCount) {
                    curCount = 0;
                    isRest = !isRest;
                }

                burstData.isRest [channel] = isRest;
                burstData.curCount [channel] = curCount;

                return ret;
            }

            case PulsarMaskingMode::Stochastic:
                if (rack::random::uniform () > stochasticData.skipProbability [channel])
                    return PulsarMask::None;
                return (rack::random::uniform () <= stochasticData.restProbability [channel])
                    ? PulsarMask::Pulse
                    : PulsarMask::Rest;

            default: return PulsarMask::None; // Mode is invalid, do nothing (accessing any data could be UB)
        }
    }

    /*
     * PulsarDataStore
     */
    json_t* PulsarParameters::dataToJson () const {
        auto rootJ = json_object ();

        // Parameters
        json_object_set_new_auto (rootJ, "isRest", isRest);

        json_object_set_new_auto (rootJ, "frequency", frequency);
        json_object_set_new_auto (rootJ, "cluster", cluster);

        json_object_set_new_auto (rootJ, "shapeIndex", shapeIndex);
        json_object_set_new_auto (rootJ, "shaperAmount", shaperAmount);

        json_object_set_new_auto (rootJ, "windowIndex", windowIndex);
        json_object_set_new_auto (rootJ, "windowSkew", windowSkew);
        json_object_set_new_auto (rootJ, "windowAmount", windowAmount);

        // State
        json_object_set_new_auto (rootJ, "edgeFrequency", edgeFrequency);

        json_object_set_new_auto (rootJ, "pulsarPhase", pulsarPhase);
        json_object_set_new_auto (rootJ, "edgePhase", edgePhase);

        return rootJ;
    }

    bool PulsarParameters::dataFromJson (json_t* rootJ) {
        if (!json_is_object (rootJ))
            return false;

        // Parameters
        json_object_try_get_auto (rootJ, "isRest", isRest);

        json_object_try_get_auto (rootJ, "frequency", frequency);
        json_object_try_get_auto (rootJ, "cluster", cluster);

        json_object_try_get_auto (rootJ, "shapeIndex", shapeIndex);
        json_object_try_get_auto (rootJ, "shaperAmount", shaperAmount);

        json_object_try_get_auto (rootJ, "windowIndex", windowIndex);
        json_object_try_get_auto (rootJ, "windowSkew", windowSkew);
        json_object_try_get_auto (rootJ, "windowAmount", windowAmount);

        // State
        json_object_try_get_auto (rootJ, "edgeFrequency", edgeFrequency);

        json_object_try_get_auto (rootJ, "pulsarPhase", pulsarPhase);
        json_object_try_get_auto (rootJ, "edgePhase", edgePhase);

        return true;
    }

    /*
     * PulsarDataStore
     */
    json_t* PulsarDataStore::dataToJson () const {
        auto rootJ = json_object ();

        bool slotUsed [MaxPulsars];
        PulsarParameters pulsars [MaxPulsars];
        for (size_t index = 0; index < MaxPulsars; index++) {
            slotUsed [index] = getSlot (index);
            pulsars [index] = slotToParams (index);
        }

        json_object_set_new_array (rootJ, "slotUsed", slotUsed);
        json_object_set_new_array (rootJ, "pulsars", pulsars);

        return rootJ;
    }

    bool PulsarDataStore::dataFromJson (json_t* rootJ) {
        if (!json_is_object (rootJ))
            return false;

        // Fetch the arrays
        bool slotUsed [MaxPulsars] = { };
        PulsarParameters pulsars [MaxPulsars] = { };

        auto slotUsedJ = json_object_get (rootJ, "slotUsed");
        auto pulsarsJ = json_object_get (rootJ, "pulsars");
        if (!json_try_get_array (slotUsedJ, slotUsed) ||
            !json_try_get_array (pulsarsJ, pulsars))
            return false;

        // Fail if the arrays aren't the same size
        auto pulsarsLength = json_array_size (pulsarsJ);
        if (json_array_size (slotUsedJ) != pulsarsLength)
            return false;

        for (size_t index = 0; index < MaxPulsars; index++) {
            setSlot (index, slotUsed [index]);
            copyToSlot (index, pulsars [index]);
        }

        return true;
    }

    bool PulsarDataStore::getSlot (uint32_t index) const {
        assert (index < MaxPulsars);
        if (index >= MaxPulsars)
            return false;

        auto bank = index / SlotBankSize;
        auto bit = 1 << (index % SlotBankSize);
        return slotUsed [bank] & bit;
    }

    [[gnu::hot]]
    void PulsarDataStore::setSlot (uint32_t index, bool used) {
        assert (index < MaxPulsars);
        if (index >= MaxPulsars)
            return;

        auto bank = index / SlotBankSize;
        auto bit = 1 << (index % SlotBankSize);
        slotUsed [bank] = (slotUsed [bank] & ~bit) | (used ? bit : 0);
    }

    [[gnu::hot]]
    void PulsarDataStore::copyToSlot (uint32_t index, const PulsarParameters& params) {
        // Parameters
        isRest [index] = params.isRest;

        frequency [index] = params.frequency;
        cluster [index] = params.cluster;

        waveIndex [index] = std::min (static_cast<uint32_t> (params.shapeIndex), WavesCount - 2);
        waveIndexFrac [index] = std::clamp (params.shapeIndex - waveIndex [index], 0.f, 1.f);
        shaperAmount [index] = params.shaperAmount;

        windowIndex [index] = std::min (static_cast<uint32_t> (params.windowIndex), WindowsCount - 2);
        windowIndexFrac [index] = std::clamp (params.windowIndex - windowIndex [index], 0.f, 1.f);
        windowSkew [index] = params.windowSkew;
        windowAmount [index] = params.windowAmount;

        // State
        edgeFrequency [index] = params.edgeFrequency;

        pulsarPhase [index] = params.pulsarPhase;
        edgePhase [index] = params.edgePhase;
    }

    void PulsarDataStore::slotToParams (uint32_t index, PulsarParameters& params) const {
        // Parameters
        params.isRest = isRest [index] >= .5f;

        params.frequency = frequency [index];
        params.cluster = cluster [index];

        params.shapeIndex = waveIndex [index] + waveIndexFrac [index];
        params.shaperAmount = shaperAmount [index];

        params.windowIndex = windowIndex [index] + windowIndexFrac [index];
        params.windowSkew = windowSkew [index];
        params.windowAmount = windowAmount [index];

        // State
        params.edgeFrequency = edgeFrequency [index];

        params.pulsarPhase = pulsarPhase [index];
        params.edgePhase = edgePhase [index];
    }

    /*
     * NoiseBuffer
     */
    NoiseBuffer::NoiseBuffer () {
        // Fill the buffer with noise
        for (uint32_t i = 0; i < BufferSize; i++)
            buffer [i] = rack::random::uniform () * 2.f - 1.f;
    }

    void NoiseBuffer::update () {
        readIdx = rack::random::u32 () & BufferSizeMask;

        buffer [writeIdx] = rack::random::uniform () * 2.f - 1.f;
        writeIdx = (writeIdx + 1) & BufferSizeMask;
    }

    float NoiseBuffer::read () {
        auto idx = readIdx++;
        readIdx &= BufferSizeMask;
        return buffer [idx];
    }

    void NoiseBuffer::readCount (float* outBuffer, uint32_t count) {
        while (count > 0) {
            outBuffer [--count] = buffer [readIdx];
            readIdx = (readIdx + 1) & BufferSizeMask;
        }
    }

    /*
     * PulsarEngine
     */
    PulsarEngine::PulsarEngine () {
        pulsars = new PulsarDataStore [Constants::MaxPolyphony];

        blepMain = new BlepBuffer [Constants::MaxPolyphony];
        blepRest = new BlepBuffer [Constants::MaxPolyphony];

        for (uint32_t channel = 0; channel < Constants::MaxPolyphony; channel++) {
            new (blepMain + channel) BlepBuffer ();
            new (blepRest + channel) BlepBuffer ();
        }

        wavetables = getWavetables ();

        setOversampling (DefaultOversampleRate, true);

        // Make sure the MinBLEP tables have been generated
        getMinBlep ();
    }

    PulsarEngine::~PulsarEngine () {
        delete [] pulsars;

        delete [] blepMain;
        delete [] blepRest;
    }

    json_t* PulsarEngine::channelToJson (uint32_t channel) const {
        auto rootJ = json_object ();

        auto simdBank = channel / SIMDBankSize;
        auto simdSlot = channel % SIMDBankSize;

        // Parameters
        json_object_set_new_auto (rootJ, "params", parameters [channel]);

        json_object_set_new_auto (rootJ, "emissionFrequency", emissionFrequency [channel]);

        // State
        json_object_set_new_auto (rootJ, "pulsars", pulsars [channel]);

        json_object_set_new_auto (rootJ, "lastSyncValue", lastSyncValues [simdBank] [simdSlot]);
        json_object_set_new_auto (rootJ, "emissionPhase", emissionPhase [channel]);

        return rootJ;
    }

    bool PulsarEngine::channelFromJson (json_t* rootJ, uint32_t channel) {
        if (!json_is_object (rootJ))
            return false;

        auto failed = false;
        auto simdBank = channel / SIMDBankSize;
        auto simdSlot = channel % SIMDBankSize;

        // Parameters
        failed |= !json_object_try_get_auto (rootJ, "params", parameters [channel]);

        failed |= !json_object_try_get_auto (rootJ, "emissionFrequency", emissionFrequency [channel]);

        // State
        failed |= !json_object_try_get_auto (rootJ, "pulsars", pulsars [channel]);

        failed |= !json_object_try_get_auto (rootJ, "lastSyncValue", lastSyncValues [simdBank] [simdSlot]);
        failed |= !json_object_try_get_auto (rootJ, "emissionPhase", emissionPhase [channel]);

        if (failed)
            return false;

        return true;
    }

    json_t* PulsarEngine::dataToJson () const {
        auto rootJ = json_object ();

        auto channelsJ = json_array ();
        for (int channel = 0; channel < Constants::MaxPolyphony; channel++)
            json_array_append (channelsJ, channelToJson (channel));
        json_object_set_new (rootJ, "channels", channelsJ);

        json_object_set_new_auto (rootJ, "maskingData", maskingData);
        json_object_set_new_auto (rootJ, "overlapMode", overlapMode);
        json_object_set_new_auto (rootJ, "triggeredMode", triggeredMode);
        json_object_set_new_auto (rootJ, "dcBlockerOn", dcBlockerOn);

        return rootJ;
    }

    bool PulsarEngine::dataFromJson (json_t* rootJ) {
        if (!json_is_object (rootJ))
            return false;

        auto failed = false;

        auto channelsJ = json_object_get (rootJ, "channels");
        if (!json_is_array (channelsJ))
            failed |= true;
        else {
            auto channelCount = std::min (json_array_size (channelsJ), static_cast<size_t> (Constants::MaxPolyphony));

            uint32_t channel = 0;
            for (; channel < channelCount; channel++)
                failed |= !channelFromJson (json_array_get (channelsJ, channel), channel);
        }

        failed |= !json_object_try_get_auto (rootJ, "maskingData", maskingData);
        failed |= !json_object_try_get_auto (rootJ, "overlapMode", overlapMode);
        failed |= !json_object_try_get_auto (rootJ, "triggeredMode", triggeredMode);
        failed |= !json_object_try_get_auto (rootJ, "dcBlockerOn", dcBlockerOn);

        if (failed) {
            auto sampleRate = curSampleRate;
            new (this) PulsarEngine ();
            curSampleRate = sampleRate;

            return false;
        }

        updatePulsarOctaves (curSampleRate);

        return true;
    }

    void PulsarEngine::setOversampling (uint8_t factor, bool force) {
        assert (factor <= MaxOversample);

        if (!force && oversampleFactor == factor)
            return;
        if (factor > MaxOversample)
            return;

        oversampleFactor = factor;
        for (uint32_t bank = 0; bank < SIMDBankCount; bank++) {
            syncUpsampler [bank].setParams (factor);
            outputMain.decimator [bank].setParams (factor);
            outputRest.decimator [bank].setParams (factor);

            outputMain.dcBlocker [bank].setCutoffFreq (Constants::DefaultDCBlockerCutoff, curSampleRate * factor);
            outputRest.dcBlocker [bank].setCutoffFreq (Constants::DefaultDCBlockerCutoff, curSampleRate * factor);
        }

        for (uint32_t channel = 0; channel < Constants::MaxPolyphony; channel++) {
            blepMain [channel].reset ();
            blepRest [channel].reset ();
        }

        updatePulsarOctaves (curSampleRate);
    }

    void PulsarEngine::setTriggeredMode (bool enable) {
        if (triggeredMode != enable) {
            for (uint32_t channel = 0; channel < Constants::MaxPolyphony; channel++)
                emissionPhase [channel] = 0.f;
        }

        triggeredMode = enable;
    }

    void PulsarEngine::setParams (uint32_t firstChannel, const PulsarParametersUpdate& params) {
        for (uint32_t bankIdx = 0; bankIdx < SIMDBankSize; bankIdx++) {
            auto channel = firstChannel + bankIdx;

            parameters [channel].frequency = params.frequency [bankIdx];
            parameters [channel].cluster = params.cluster [bankIdx];

            parameters [channel].shapeIndex = params.shapeIndex [bankIdx];
            parameters [channel].shaperAmount = params.shaperAmount [bankIdx];

            parameters [channel].windowIndex = params.windowIndex [bankIdx];
            parameters [channel].windowSkew = params.windowSkew [bankIdx];
            parameters [channel].windowAmount = params.windowAmount [bankIdx];
        }
    }

    void PulsarEngine::setMaskingBurst (uint32_t firstChannel, VectorI burstCount, VectorI restCount) {
        maskingData.setBurst (firstChannel, burstCount, restCount);
    }

    void PulsarEngine::setMaskingStochastic (uint32_t firstChannel, VectorF restProbability, VectorF noneProbability) {
        maskingData.setStochastic (firstChannel, restProbability, noneProbability);
    }

    void PulsarEngine::setChannelCount (uint32_t count) {
        channelCount = std::clamp (count, 1u, static_cast<uint32_t> (Constants::MaxPolyphony));
    }

    void PulsarEngine::setActiveOutputs (bool main, bool rest) {
        outputMain.outputActive = main;
        outputRest.outputActive = rest;
    }

    [[gnu::hot]]
    void PulsarEngine::emitPulsar (PulsarProcessArgs& args, uint32_t channel, bool isRest, float sampleOffset) {
        // Don't emit pulsars if the respective outputs aren't active
        if ((!isRest && !outputMain.outputActive) || (isRest && !outputRest.outputActive))
            return;

        const auto& params = parameters [channel];
        auto& pulsars = this->pulsars [channel];

        // Drop the pulsaret if it would alias
        if (params.frequency * params.cluster >= args.sampleRate / 2.f)
            return;

        uint32_t pulsarIndex = MaxPulsars;
        for (uint32_t i = 0; i < SlotBankCount; i++) {
            auto idx = __builtin_ffs (~pulsars.slotUsed [i] & 0x0000FFFF);
            if (idx > 0) {
                pulsarIndex = i * SlotBankSize + (idx - 1);
                break;
            }
        }

        // All slots occupied, can't emit pulsar
        if (pulsarIndex >= MaxPulsars)
            return;

        auto deltaPhase = params.frequency / args.sampleRate;
        auto basePhase = -sampleOffset * deltaPhase;

        // Parameters
        pulsars.setSlot (pulsarIndex, true);
        pulsars.copyToSlot (pulsarIndex, params);

        pulsars.isRest [pulsarIndex] = isRest ? 1.f : 0.f;

        // State
        pulsars.edgeFrequency [pulsarIndex] = 0.f;

        pulsars.pulsarPhase [pulsarIndex] = basePhase;
        pulsars.edgePhase [pulsarIndex] = 0.f;

        setPulsarOctave (channel, pulsarIndex);

        if (!overlapMode) {
            auto restMask = isRest ? VectorF::mask () : VectorF::zero ();

            // Calculate the actual edge frequency
            auto maxEdgeFreq = calculateMaxEdgeFrequency (args.sampleRate);
            auto edgeFreq = std::fmin (1.f / args.edgeFactor, maxEdgeFreq);
            edgeFreq = rack::simd::fmax (edgeFreq, params.frequency);

            for (uint32_t slotBankIdx = 0; slotBankIdx < SlotBankCount; slotBankIdx++) {
                auto baseSlotIndex = slotBankIdx * SlotBankSize;
                auto slotBank = pulsars.slotUsed [slotBankIdx];

                if (slotBank == 0)
                    continue;

                for (uint32_t subBankIdx = 0; subBankIdx < SlotBankSize; subBankIdx += SIMDBankSize) {
                    auto baseIndex = baseSlotIndex + subBankIdx;
                    auto slot = baseIndex + VectorF (0, 1, 2, 3);

                    auto slotsUsed = (slotBank >> subBankIdx) & 0x0F;

                    if (slotsUsed == 0)
                        continue;

                    auto slotsUsedVec = rack::simd::movemaskInverse<VectorF> (slotsUsed);

                    // Get parameters
                    auto pulsarRest = VectorF::load (pulsars.isRest + baseIndex) >= .5f;
                    auto edgeFrequency = VectorF::load (pulsars.edgeFrequency + baseIndex);

                    // Calculate slot mask
                    auto slotMask = (slot != pulsarIndex)
                                  & (pulsarRest ^ ~restMask)
                                  & (edgeFrequency <= 0.f)
                                  & slotsUsedVec;

                    if ((rack::simd::movemask (slotMask) & 0x0F) == 0)
                        continue;

                    // Get phases
                    auto edgePhase = VectorF::load (pulsars.edgePhase + baseIndex);
                    auto pulsarPhase = VectorF::load (pulsars.pulsarPhase + baseIndex);

                    // Calculate and set edge frequency and phase
                    auto edgeDelta = edgeFreq * args.sampleTime;
                    auto newEdgePhase = -sampleOffset * edgeDelta;

                    // Kill off pulsars that haven't started yet
                    auto killMask = slotMask & (pulsarPhase <= 0.f);
                    slotBank ^= rack::simd::movemask (killMask) << subBankIdx;

                    edgeFrequency = rack::simd::ifelse (slotMask, edgeFreq, edgeFrequency);
                    edgePhase = rack::simd::ifelse (slotMask, newEdgePhase, edgePhase);

                    edgeFrequency.store (pulsars.edgeFrequency + baseIndex);
                    edgePhase.store (pulsars.edgePhase + baseIndex);
                }

                pulsars.slotUsed [slotBankIdx] = slotBank;
            }
        }
    }

    [[gnu::hot]]
    void PulsarEngine::processPulsarQuad (PulsarFrameArgs& args) {
        using Math::calculateZeroCrossing;
        using rack::simd::clamp;
        using rack::simd::ifelse;
        using rack::simd::movemask;

        auto osFactor = oversampleFactor;

        auto slotMask = args.slotMask;
        auto baseIndex = args.baseIndex;

        auto& pulsars = *args.pulsars;
        auto& wavetables = *args.wavetables;

        float noiseArr [SIMDBankSize];
        noiseBuffer.readCount (noiseArr, SIMDBankSize);
        auto noiseVec = VectorF::load (noiseArr);
        // Mask the noise
        noiseVec &= (VectorF) (VectorI::load ((int32_t*) (pulsars.waveIndex + baseIndex)) + 1) >= WavesCount - 1;

        // Parameters
        auto freq = VectorF::load (pulsars.frequency + baseIndex);
        auto cluster = VectorF::load (pulsars.cluster + baseIndex);
        auto windowAmount = VectorF::load (pulsars.windowAmount + baseIndex);
        auto restMask = VectorF::load (pulsars.isRest + baseIndex) >= .5f;
        auto restMaskInt = movemask (restMask);

        auto waveIndexFrac = VectorF::load (pulsars.waveIndexFrac + baseIndex);
        auto windowIndexFrac = VectorF::load (pulsars.windowIndexFrac + baseIndex);

        // State
        auto usedMask = rack::simd::movemaskInverse<VectorF> (slotMask);
        auto pulsarPhase = VectorF::load (pulsars.pulsarPhase + baseIndex);
        auto edgePhase = VectorF::load (pulsars.edgePhase + baseIndex);

        auto pulsarPhaseIncrement = (freq * args.osSampleTime) & usedMask;
        auto edgePhaseIncrement = (VectorF::load (pulsars.edgeFrequency + baseIndex) * args.osSampleTime) & usedMask;

        DSP::WavetableSampler wave0Sampler [SIMDBankSize];
        DSP::WavetableSampler wave1Sampler [SIMDBankSize];
        DSP::WavetableSampler window0Sampler [SIMDBankSize];
        DSP::WavetableSampler window1Sampler [SIMDBankSize];

        for (uint32_t slot = 0; slot < SIMDBankSize; slot++) {
            auto slotIdx = baseIndex + slot;

            auto wave0 = pulsars.waveIndex [slotIdx];
            auto frame = pulsars.shaperAmount [slotIdx];
            wave0Sampler [slot] = getSampler (&wavetables.waves [wave0    ], frame, pulsars.wave0Octave [slotIdx]);
            wave1Sampler [slot] = getSampler (&wavetables.waves [wave0 + 1], frame, pulsars.wave1Octave [slotIdx]);

            auto window0 = pulsars.windowIndex [slotIdx];
            frame = pulsars.windowSkew [slotIdx];
            window0Sampler [slot] = getSampler (&wavetables.windows [window0    ], frame, pulsars.window0Octave [slotIdx]);
            window1Sampler [slot] = getSampler (&wavetables.windows [window0 + 1], frame, pulsars.window1Octave [slotIdx]);
        }

        auto calculateSignal = [&] (VectorF windowPhase, VectorF edgePhase) {
            auto wavePhase = windowPhase * cluster;
            wavePhase -= rack::simd::floor (wavePhase);

            int32_t waveIndices [SIMDBankSize], windowIndices [SIMDBankSize];
            VectorF waveFrac, windowFrac;
            calcSampleIndex (wavePhase, waveIndices, waveFrac);
            calcSampleIndex (windowPhase, windowIndices, windowFrac);

            // Generate signal and window
            float sample0ArrA [SIMDBankSize], sample0ArrB [SIMDBankSize];
            float sample1ArrA [SIMDBankSize], sample1ArrB [SIMDBankSize];

            for (uint32_t slot = 0; slot < SIMDBankSize; slot++) {
                auto sampleIndex = static_cast<uint32_t> (waveIndices [slot]);
                sample0ArrA [slot] = wave0Sampler [slot].sample (sampleIndex);
                sample0ArrB [slot] = wave0Sampler [slot].sample (sampleIndex + 1);
                sample1ArrA [slot] = wave1Sampler [slot].sample (sampleIndex);
                sample1ArrB [slot] = wave1Sampler [slot].sample (sampleIndex + 1);
            }

            auto signal = Math::lerp (
                Math::lerp (VectorF::load (sample0ArrA), VectorF::load (sample0ArrB), waveFrac),
                Math::lerp (VectorF::load (sample1ArrA), VectorF::load (sample1ArrB), waveFrac) + noiseVec,
                waveIndexFrac);

            for (uint32_t slot = 0; slot < SIMDBankSize; slot++) {
                auto sampleIndex = static_cast<uint32_t> (windowIndices [slot]);
                sample0ArrA [slot] = window0Sampler [slot].sample (sampleIndex);
                sample0ArrB [slot] = window0Sampler [slot].sample (sampleIndex + 1);
                sample1ArrA [slot] = window1Sampler [slot].sample (sampleIndex);
                sample1ArrB [slot] = window1Sampler [slot].sample (sampleIndex + 1);
            }

            auto windowSignal = Math::lerp (
                Math::lerp (VectorF::load (sample0ArrA), VectorF::load (sample0ArrB), windowFrac),
                Math::lerp (VectorF::load (sample1ArrA), VectorF::load (sample1ArrB), windowFrac),
                windowIndexFrac);

            // Apply windowing
            signal *= Math::lerp (VectorF (1.f), windowSignal, windowAmount);
            signal *= edgeWindow (edgePhase);

            return signal;
        };

        auto& minBlep = getMinBlep ();
        auto insertBLEP = [&] (uint32_t mask, VectorF signals, VectorI sampleIdx, VectorF sampleFracs, bool blamp) {
            for (uint32_t slot = 0; slot < SIMDBankSize; slot++) {
                if ((mask & (1 << slot)) == 0)
                    continue;

                auto signal = signals [slot];
                if (std::fabs (signal) < 1e-8f)
                    continue;

                auto* blep = (restMaskInt & (1 << slot)) == 0 ? args.blepMain : args.blepRest;
                auto blepBuffer = blep->startData () + sampleIdx [slot];
                auto sampleFrac = sampleFracs [slot];

                if (!blamp)
                    minBlep.insertDiscontinuity (sampleFrac, signal, blepBuffer);
                else
                    minBlep.insertSlopeDiscontinuity (sampleFrac, signal, blepBuffer);
            }
        };

        // Pulsar start BLEP
        if (auto blepMask = (pulsarPhase <= 0) & usedMask; auto blepMaskInt = movemask (blepMask)) {
            auto crossTime = calculateZeroCrossing (pulsarPhase, pulsarPhase + pulsarPhaseIncrement * osFactor) * osFactor;
            auto crossFrac = crossTime - rack::simd::floor (crossTime);
            auto sampleIdx = VectorI (crossTime);

            // Make sure the mask is correct
            blepMask &= (crossTime >= 0) & (crossTime <= osFactor);
            blepMaskInt = movemask (blepMask);

            auto magnitude = calculateSignal (0.f, 0.f);
            insertBLEP (blepMaskInt, magnitude, sampleIdx, crossFrac, false);

            // Calculate and apply BLAMP
            auto lineRun = 1.f / WavetableLength;
            auto lineY0 = calculateSignal (0.f, 0.f);
            auto lineY1 = calculateSignal (lineRun, 0.f);

            auto slope = (lineY1 - lineY0) / lineRun;
            slope *= pulsarPhaseIncrement;

            insertBLEP (blepMaskInt, slope, sampleIdx, crossFrac, true);
        }

        VectorF *mainSignal = args.mainSignal;
        VectorF *restSignal = args.restSignal;
        for (uint8_t sampleIdx = 0; sampleIdx < osFactor; sampleIdx++) {
            // Advance phase
            auto prevPulsarPhase = pulsarPhase;
            auto prevEdgePhase = edgePhase;

            pulsarPhase += pulsarPhaseIncrement & usedMask;
            edgePhase += edgePhaseIncrement & usedMask;

            // Calculate the signal
            auto windowPhase = clamp (pulsarPhase, 0, 1);
            auto signal = calculateSignal (windowPhase, clamp (edgePhase, 0, 1));

            // Accumulate the signal
            signal &= usedMask;
            *(mainSignal++) += signal & ~restMask;
            *(restSignal++) += signal & restMask;

            // Pulsar end BLEP/BLAMP
            if (
                auto blepMask = (prevPulsarPhase < 1) & (pulsarPhase >= 1);
                auto blepMaskInt = movemask (blepMask) & 0x0F
            ) {
                auto phaseFrac = calculateZeroCrossing (prevPulsarPhase - 1, pulsarPhase - 1);
                auto blepEdge = clamp (prevEdgePhase + phaseFrac * edgePhaseIncrement, 0, 1);

                auto signalValue = calculateSignal (1.f, blepEdge);

                // Calculate and apply BLEP
                auto magnitude = -signalValue;
                insertBLEP (blepMaskInt, magnitude, sampleIdx + 1, phaseFrac, false);

                // Calculate and apply BLAMP
                auto lineRun = 1.f / WavetableLength;
                auto edgeRun = lineRun / pulsarPhaseIncrement * edgePhaseIncrement;
                auto lineY0 = calculateSignal (1.f - lineRun, blepEdge - edgeRun);
                auto lineY1 = signalValue;

                auto slope = (lineY1 - lineY0) / lineRun;
                slope *= -pulsarPhaseIncrement;

                insertBLEP (blepMaskInt, slope, sampleIdx, phaseFrac, true);
            }

            usedMask &= (pulsarPhase < 1) & (edgePhase < 1);
        }

        // Store phase
        pulsarPhase.store (pulsars.pulsarPhase + baseIndex);
        edgePhase.store (pulsars.edgePhase + baseIndex);

        // Update the used slots
        args.slotMask &= movemask (usedMask) & 0x0F;
    }

    [[gnu::hot]]
    void PulsarEngine::processPulsars (PulsarProcessArgs& args, PulsarOutput& pulsarOut, uint32_t channel, uint32_t bankIdx) {
        auto& pulsars = this->pulsars [channel];
        auto osFactor = oversampleFactor;

        PulsarFrameArgs frameArgs = { };
        frameArgs.osSampleRate = args.sampleRate * osFactor;
        frameArgs.osSampleTime = 1.f / frameArgs.osSampleRate;

        frameArgs.blepMain = blepMain + channel;
        frameArgs.blepRest = blepRest + channel;

        frameArgs.pulsars = &pulsars;
        frameArgs.wavetables = args.wavetables;

        for (uint32_t slotBankIdx = 0; slotBankIdx < SlotBankCount; slotBankIdx++) {
            auto slotBank = pulsars.slotUsed [slotBankIdx];
            if (slotBank == 0)
                continue;

            auto slotBankBaseIdx = slotBankIdx * SlotBankSize;
            for (uint32_t bankSubIdx = 0; bankSubIdx < SlotBankSize; bankSubIdx += SIMDBankSize) {
                frameArgs.slotMask = (slotBank >> bankSubIdx) & 0x0F;
                if (frameArgs.slotMask == 0)
                    continue;

                frameArgs.baseIndex = slotBankBaseIdx + bankSubIdx;
                processPulsarQuad (frameArgs);

                slotBank &= ~(0x0F << bankSubIdx);
                slotBank |= frameArgs.slotMask << bankSubIdx;
            }

            pulsars.slotUsed [slotBankIdx] = slotBank;
        }

        for (uint8_t sampleIdx = 0; sampleIdx < osFactor; sampleIdx++) {
            auto mainSignal = Math::hsum (frameArgs.mainSignal [sampleIdx]);
            auto restSignal = Math::hsum (frameArgs.restSignal [sampleIdx]);

            mainSignal += frameArgs.blepMain->shift ();
            restSignal += frameArgs.blepRest->shift ();

            pulsarOut.mainSignal [sampleIdx] [bankIdx] = mainSignal;
            pulsarOut.restSignal [sampleIdx] [bankIdx] = restSignal;
        }
    }

    VectorF PulsarEngine::processSampleBlock (VectorF* buffer, uint32_t simdBank, bool isRest) {
        auto& output = !isRest ? outputMain : outputRest;
        auto& dcBlocker = output.dcBlocker [simdBank];
        auto dcBlockerOn = this->dcBlockerOn;

        auto osFactor = oversampleFactor;
        for (int i = 0; i < osFactor; i++) {
            auto signal = buffer [i];

            if (dcBlockerOn)
                signal = dcBlocker.process (signal);

            buffer [i] = softClip (signal);
        }

        return output.decimator [simdBank].process (buffer) * 5.f;
    }

    [[gnu::hot]]
    void PulsarEngine::processPulsars (PulsarProcessArgs& args) {
        for (uint32_t channel = 0, simdBank = 0; channel < channelCount; channel += SIMDBankSize, simdBank++) {
            PulsarOutput output;

            auto bankSize = std::min (channelCount - channel, SIMDBankSize);
            for (uint32_t bankIndex = 0; bankIndex < bankSize; bankIndex++)
                processPulsars (args, output, channel + bankIndex, bankIndex);

            if (outputMain.outputActive)
                processSampleBlock (output.mainSignal, simdBank, false).store (args.mainOut + channel);
            if (outputRest.outputActive)
                processSampleBlock (output.restSignal, simdBank, true).store (args.restOut + channel);
        }
    }

    [[gnu::hot]]
    void PulsarEngine::processEmission (PulsarProcessArgs& args) {
        auto triggeredModeMask = !triggeredMode ? VectorF::mask () : VectorF::zero ();

        for (uint32_t bank = 0, baseChannel = 0; baseChannel < channelCount; bank++, baseChannel += SIMDBankSize) {
            auto emitMask = VectorF::zero ();

            auto deltaPhase = VectorF::load (emissionFrequency + baseChannel) * args.sampleTime;
            auto phase = VectorF::load (emissionPhase + baseChannel);

            auto prevPhase = phase;
            phase += deltaPhase & triggeredModeMask;
            emitMask |= (phase >= 1.f) & triggeredModeMask;

            if (args.syncEnabled) {
                auto syncValue = VectorF::load (args.syncVoltages + baseChannel);
                auto deltaSync = syncValue - lastSyncValues [bank];
                auto syncCrossing = -lastSyncValues [bank] / deltaSync;
                lastSyncValues [bank] = syncValue;

                auto sync = (syncCrossing > 0.f) & (syncCrossing <= 1.f) & (syncValue >= 0.f);
                phase = rack::simd::ifelse (sync, (1.f - syncCrossing) * deltaPhase, phase);
                emitMask |= sync;
            }

            phase -= rack::simd::floor (phase);
            phase.store (emissionPhase + baseChannel);

            auto emitMaskInt = rack::simd::movemask (emitMask);
            auto zeroCross = rack::simd::clamp (Math::calculateZeroCrossing (prevPhase - 1, phase), 0.f, 1.f);

            auto bankSize = std::min (channelCount - baseChannel, SIMDBankSize);
            for (uint32_t bankIdx = 0; bankIdx < bankSize; bankIdx++) {
                if (!(emitMaskInt & (1 << bankIdx)))
                    continue;

                auto channel = baseChannel + bankIdx;
                auto mask = maskingData.process (channel);
                if (mask != PulsarMask::None)
                    emitPulsar (args, channel, mask == PulsarMask::Rest, zeroCross [bankIdx]);
            }
        }
    }

    void PulsarEngine::process (PulsarProcessArgs& args) {
        args.wavetables = &(*this->wavetables);

        noiseBuffer.update ();

        processEmission (args);
        processPulsars (args);
    }

    [[gnu::hot]]
    void PulsarEngine::setPulsarOctave (uint32_t channel, uint32_t slot) {
        auto& pulsars = this->pulsars [channel];
        auto& wavetables = *(this->wavetables);
        auto oversampled = oversampleFactor > 1;
        auto sampleRate = (oversampleFactor > 2) ? (curSampleRate * 2) : curSampleRate;

        auto normalizedFreq = pulsars.frequency [slot] / sampleRate;
        auto waveFreq = normalizedFreq * pulsars.cluster [slot];

        auto wave0 = pulsars.waveIndex [slot];
        pulsars.wave0Octave [slot] = calcOctave (wavetables.waves [wave0], waveFreq, oversampled);
        pulsars.wave1Octave [slot] = calcOctave (wavetables.waves [wave0 + 1], waveFreq, oversampled);

        auto window0 = pulsars.windowIndex [slot];
        pulsars.window0Octave [slot] = calcOctave (wavetables.windows [window0], normalizedFreq, oversampled);
        pulsars.window1Octave [slot] = calcOctave (wavetables.windows [window0 + 1], normalizedFreq, oversampled);
    }

    void PulsarEngine::updatePulsarOctaves (float sampleRate) {
        for (uint32_t channel = 0; channel < Constants::MaxPolyphony; channel++) {
            auto& pulsars = this->pulsars [channel];

            for (uint32_t slotBankIdx = 0; slotBankIdx < SlotBankCount; slotBankIdx++) {
                auto slotBank = pulsars.slotUsed [slotBankIdx];
                if (slotBank == 0)
                    continue;

                auto slotBankBaseIdx = slotBankIdx * SlotBankSize;
                for (uint32_t i = 0; i < SlotBankSize; i++) {
                    if ((slotBank & (1 << i)) == 0)
                        continue;

                    setPulsarOctave (channel, slotBankBaseIdx + i);
                }
            }
        }
    }

    void PulsarEngine::onSampleRateChange (float newSampleRate) {
        if (newSampleRate == curSampleRate)
            return;

        curSampleRate = newSampleRate;
        setOversampling (oversampleFactor, true);
    }
}