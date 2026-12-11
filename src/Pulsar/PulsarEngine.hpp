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

#pragma once

#include "../DSP/Wavetable.hpp"
#include "../DSP/Resamplers.hpp"
#include "../DSP/MinBlep.hpp"
#include "../PluginDef.hpp"

namespace OuroborosModules::Modules::Pulsar {
    typedef uint16_t SlotBankType;
    static constexpr uint32_t MaxPulsars = 16;
    static constexpr uint32_t SlotBankSize = sizeof (SlotBankType) * 8;
    static constexpr uint32_t SlotBankCount = (MaxPulsars + SlotBankSize - 1) / SlotBankSize;

    static constexpr uint32_t WavetableLength = 2048; // Must be a power of two
    static constexpr uint32_t WavesCount = 5;
    static constexpr uint32_t WindowsCount = 4;

    static constexpr uint8_t DefaultOversampleRate = 4;
    static constexpr uint8_t MaxOversample = 16;

    static constexpr uint32_t SIMDBankSize = 4;
    static constexpr uint32_t SIMDBankCount = static_cast<uint32_t> (static_cast<float> (Constants::MaxPolyphony) / SIMDBankSize + .5f);
    using VectorF = rack::simd::Vector<float, SIMDBankSize>;
    using VectorI = rack::simd::Vector<int32_t, SIMDBankSize>;

    static constexpr uint32_t MinBlep_Crossings = 16;
    static constexpr uint32_t MinBlep_Oversamples = 16;
    static constexpr uint32_t MinBlepBufferSize = MinBlep_Crossings * MinBlep_Oversamples * MaxOversample + MaxOversample + 1;
    using BlepBuffer = DSP::MinBlepBuffer<MinBlepBufferSize, float>;

    /*
     * Wavetables
     */
    struct PulsarWavetables {
        DSP::Wavetable waves [WavesCount] = { };
        DSP::Wavetable windows [WindowsCount] = { };
    };

    std::shared_ptr<PulsarWavetables> getWavetables ();

    [[using gnu: always_inline, hot]]
    inline DSP::WavetableSampler getSampler (const DSP::Wavetable* wavetable, float frame, uint32_t octave) {
        auto frameCount = wavetable->getFrameCount ();
        auto frameIndex = std::min (static_cast<uint32_t> (frame * (frameCount - 1)), frameCount - 1);

        return wavetable->getSampler (frameIndex, octave);
    }

    [[using gnu: always_inline, hot]]
    inline void calcSampleIndex (float phase, uint32_t& sampleIndexInt, float& sampleFrac) {
        auto sampleIndex = phase * WavetableLength;

        sampleIndexInt = static_cast<uint32_t> (sampleIndex);
        sampleFrac = sampleIndex - sampleIndexInt;
        sampleIndexInt &= (WavetableLength - 1u);
    }

    template<typename T, int U>
    [[using gnu: always_inline, hot]]
    inline void calcSampleIndex (rack::simd::Vector<T, U> phase, int32_t* indexOut, rack::simd::Vector<T, U>& fracOut) {
        using int32_U = rack::simd::Vector<int32_t, U>;

        auto sampleIndex = phase * WavetableLength;

        auto sampleIndexFloor = rack::simd::floor (sampleIndex);
        auto sampleIndexInt = static_cast<int32_U> (sampleIndexFloor);

        fracOut = sampleIndex - sampleIndexFloor;
        (sampleIndexInt & static_cast<int32_t> (WavetableLength - 1u)).store (indexOut);
    }

    /*
     * Masking
     */
    enum class PulsarMaskingMode {
        Invalid, // Not used for anything, it's here to catch errors
        Burst,
        Stochastic
    };

    enum class PulsarMask {
        None,
        Pulse,
        Rest,
    };

    struct PulsarMaskingData {
      private:
        using int32_4 = rack::simd::int32_4;
        using float_4 = rack::simd::float_4;

        PulsarMaskingMode mode = PulsarMaskingMode::Invalid;
        union {
            struct {
                // Parameters
                int32_t burstCount [Constants::MaxPolyphony];
                int32_t restCount [Constants::MaxPolyphony];

                // State
                int32_t curCount [Constants::MaxPolyphony];
                int32_t isRest [Constants::MaxPolyphony];
            } burstData;

            struct {
                // Parameters
                float restProbability [Constants::MaxPolyphony];
                float skipProbability [Constants::MaxPolyphony];
            } stochasticData;
        };

      public:
        PulsarMaskingData () { setBurstMode (); }

        PulsarMaskingMode getMode () { return mode; }
        void setBurstMode ();
        void setStochasticMode ();
        void setBurst (uint32_t firstChannel, int32_4 burstCount, int32_4 restCount);
        void setStochastic (uint32_t firstChannel, float_4 restProb, float_4 noneProb);

        PulsarMask process (uint32_t channel);

        json_t* dataToJson () const;
        bool dataFromJson (json_t* rootJ);
    };

    /*
     * Pulsar data
     */
    struct PulsarProcessArgs {
        float sampleRate = 0.f;
        float sampleTime = 0.f;

        float edgeFactor = 0.f;

        bool syncEnabled = false;
        float syncVoltages [Constants::MaxPolyphony] = { };

        float* mainOut = nullptr;
        float* restOut = nullptr;

        // Internal state
        PulsarWavetables* wavetables = nullptr;
    };

    struct PulsarParametersUpdate {
        rack::simd::float_4 frequency = 0.f;
        rack::simd::float_4 cluster = 0.f;

        rack::simd::float_4 shapeIndex = 0.f;
        rack::simd::float_4 shaperAmount = 0.f;

        rack::simd::float_4 windowIndex = 0.f;
        rack::simd::float_4 windowSkew = 0.f;
        rack::simd::float_4 windowAmount = 0.f;
    };

    struct PulsarParameters {
        // Parameters
        bool isRest = false;

        float frequency = 0.f;
        float cluster = 0.f;

        float shapeIndex = 0.f;
        float shaperAmount = 0.f;

        float windowIndex = 0.f;
        float windowSkew = 0.f;
        float windowAmount = 0.f;

        // State
        float edgeFrequency = 0.f;

        float pulsarPhase = 0.f;
        float edgePhase = 0.f;

        json_t* dataToJson () const;
        bool dataFromJson (json_t* rootJ);
    };

    struct PulsarDataStore {
        SlotBankType slotUsed [SlotBankCount] = { };

        // Parameters
        alignas (16) float isRest [MaxPulsars] = { };

        float frequency [MaxPulsars] = { };
        float cluster [MaxPulsars] = { };

        uint32_t waveIndex [MaxPulsars] = { };
        float waveIndexFrac [MaxPulsars] = { };
        float shaperAmount [MaxPulsars] = { };

        uint32_t windowIndex [MaxPulsars] = { };
        float windowIndexFrac [MaxPulsars] = { };
        float windowSkew [MaxPulsars] = { };
        float windowAmount [MaxPulsars] = { };

        // State
        float edgeFrequency [MaxPulsars] = { };

        float pulsarPhase [MaxPulsars] = { };
        float edgePhase [MaxPulsars] = { };

        uint32_t wave0Octave [MaxPulsars] = { };
        uint32_t wave1Octave [MaxPulsars] = { };
        uint32_t window0Octave [MaxPulsars] = { };
        uint32_t window1Octave [MaxPulsars] = { };

        json_t* dataToJson () const;
        bool dataFromJson (json_t* rootJ);

        bool getSlot (uint32_t index) const;
        void setSlot (uint32_t index, bool used);
        void copyToSlot (uint32_t index, const PulsarParameters& params);
        void slotToParams (uint32_t index, PulsarParameters& params) const;
        PulsarParameters slotToParams (uint32_t index) const {
            PulsarParameters params {};
            slotToParams (index, params);
            return params;
        }
    };

    struct NoiseBuffer {
        static constexpr uint32_t BufferSize = 16; // Must be a power of two
        static constexpr uint32_t BufferSizeMask = (BufferSize - 1);

        float buffer [BufferSize];
        uint32_t writeIdx = 0;
        uint32_t readIdx = 0;

    public:
        NoiseBuffer ();

        void update ();
        float read ();
        void readCount (float* outBuffer, uint32_t count);
    };

    /*
     * Engine
     */
    struct PulsarEngine {
        struct PulsarFrameArgs {
            // All
            float osSampleRate = 0.f;
            float osSampleTime = 0.f;

            PulsarDataStore* pulsars = nullptr;
            PulsarWavetables* wavetables = nullptr;

            VectorF mainSignal [MaxOversample] = { };
            VectorF restSignal [MaxOversample] = { };

            BlepBuffer* blepMain = nullptr;
            BlepBuffer* blepRest = nullptr;

            // Per-quad
            uint32_t baseIndex = 0;
            uint32_t slotMask = 0;
        };

        struct PulsarOutput {
            VectorF mainSignal [MaxOversample] = { };
            VectorF restSignal [MaxOversample] = { };
        };

        struct OutputData {
            bool outputActive = false;

            DSP::DCBlocker<VectorF> dcBlocker [SIMDBankCount] = { };
            DSP::OptimizedHalfBandDecimator<VectorF> decimator [SIMDBankCount] = { };
        };

      private:
        // Parameters
        PulsarParameters parameters [Constants::MaxPolyphony];

        float emissionFrequency [Constants::MaxPolyphony] = { };

        bool overlapMode = false;
        bool triggeredMode = false;

        uint32_t channelCount = 1;

        bool dcBlockerOn = false;

        // State
        float curSampleRate = 0.f;
        PulsarDataStore* pulsars = nullptr;
        PulsarMaskingData maskingData;

        OutputData outputMain = { };
        OutputData outputRest = { };

        BlepBuffer* blepMain = nullptr;
        BlepBuffer* blepRest = nullptr;

        VectorF lastSyncValues [SIMDBankCount] = { };
        float emissionPhase [Constants::MaxPolyphony] = { };

        std::shared_ptr<PulsarWavetables> wavetables = nullptr;
        NoiseBuffer noiseBuffer;

        uint8_t oversampleFactor = 1;
        DSP::OptimizedHalfBandInterpolator<VectorF> syncUpsampler [SIMDBankCount];

      public:
        PulsarEngine ();
        ~PulsarEngine ();

        PulsarEngine (const PulsarEngine& x) = delete;
        void operator= (const PulsarEngine& x) = delete;

        json_t* channelToJson (uint32_t channel) const;
        bool channelFromJson (json_t* rootJ, uint32_t channel);

        json_t* dataToJson () const;
        bool dataFromJson (json_t* rootJ);

        void setOversampling (uint8_t factor, bool force);
        void setDCBlocker (bool enable) { dcBlockerOn = enable; }

        void setOverlapMode (bool overlap) { overlapMode = overlap; }
        void setTriggeredMode (bool enable);

        float getEmissionFrequency (uint32_t channel) { return emissionFrequency [channel]; }
        void setEmissionFrequency (uint32_t firstChannel, VectorF freq) { freq.store (emissionFrequency + firstChannel); }
        void setEmissionFrequency (uint32_t channel, float freq) { emissionFrequency [channel] = freq; }

        const PulsarParameters& getParams (uint32_t channel) const { return parameters [channel]; }
        void setParams (uint32_t channel, const PulsarParameters& params) { parameters [channel] = params; }
        void setParams (uint32_t firstChannel, const PulsarParametersUpdate& params);

        void setMaskingModeBurst () { maskingData.setBurstMode (); }
        void setMaskingModeStochastic () { maskingData.setStochasticMode (); }
        void setMaskingBurst (uint32_t firstChannel, rack::simd::int32_4 burstCount, rack::simd::int32_4 restCount);
        void setMaskingStochastic (uint32_t firstChannel, VectorF restProbability, VectorF noneProbability);

        uint32_t getChannelCount () const { return channelCount; }
        void setChannelCount (uint32_t count);
        void setActiveOutputs (bool main, bool rest);

        void emitPulsar (PulsarProcessArgs& args, uint32_t channel, bool isRest, float sampleOffset);

        inline void processPulsarQuad (PulsarFrameArgs& args);
        VectorF processSampleBlock (VectorF* buffer, uint32_t simdBank, bool isRest);
        void processPulsars (PulsarProcessArgs& args, PulsarOutput& pulsarOut, uint32_t channel, uint32_t bankIdx);
        void processPulsars (PulsarProcessArgs& args);
        void processEmission (PulsarProcessArgs& args);
        void process (PulsarProcessArgs& args);

        void setPulsarOctave (uint32_t channel, uint32_t slot);
        void updatePulsarOctaves (float sampleRate);
        void onSampleRateChange (float newSampleRate);
    };
}