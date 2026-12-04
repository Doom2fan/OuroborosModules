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

#include "Pulsar.hpp"

#include "../JsonUtils.hpp"
#include "../Math.hpp"
#include "../ModuleHelpers.hpp"

namespace OuroborosModules {
    rack::plugin::Model* modelPulsar = createModel<Modules::Pulsar::PulsarWidget> ("Pulsar");
}

namespace OuroborosModules::Modules::Pulsar {
    /*
     * Burst count helpers
     */
    uint32_t burstToInt (float v) {
        return static_cast<uint32_t> (std::round (v));
    }

    VectorI burstToInt (rack::simd::float_4 v) {
        return static_cast<VectorI> (rack::simd::round (v));
    }

    struct BurstCountQuantity : rack::engine::ParamQuantity {
        float getDisplayValue () override {
            auto module = reinterpret_cast<PulsarModule*> (this->module);

            if (module != nullptr && module->maskingMode == PulsarMaskingMode::Burst)
                return burstToInt (ParamQuantity::getDisplayValue ());

            return ParamQuantity::getDisplayValue ();
        }

        std::string getUnit () override {
            auto module = reinterpret_cast<PulsarModule*> (this->module);

            if (module != nullptr) {
                switch (module->maskingMode) {
                    default:
                    case PulsarMaskingMode::Burst: return "";
                    case PulsarMaskingMode::Stochastic: return "%";
                }
            } else
                return "%";
        }
    };

    /*
     * Frequency helpers
     */
    struct FrequencyQuantity : rack::engine::ParamQuantity {
        float getCenterFreq () {
            auto module = reinterpret_cast<PulsarModule*> (this->module);
            return module != nullptr ? module->centerMainFreq : rack::dsp::FREQ_C4;
        }

        float getDisplayValue () override {
            return voctToFrequency (ParamQuantity::getDisplayValue (), getCenterFreq ());
        }

        void setDisplayValue (float displayValue) override {
            ParamQuantity::setDisplayValue (frequencyToVOct (displayValue, getCenterFreq ()));
        }
    };

    /*
     * Formant helpers
     */
    static const float FormantMinVOct = -4;
    static const float FormantMaxVOct = 6;

    struct FormantQuantity : rack::engine::ParamQuantity {
        float getDisplayValue () override {
            auto displayValue = ParamQuantity::getDisplayValue ();
            auto module = reinterpret_cast<PulsarModule*> (this->module);

            if (module != nullptr && module->formantMode != PulsarFormantMode::Coupled)
                return voctToFrequency (displayValue, module->centerFormantFreq);

            return displayValue;
        }

        void setDisplayValue (float displayValue) override {
            auto module = reinterpret_cast<PulsarModule*> (this->module);

            if (module != nullptr && module->formantMode != PulsarFormantMode::Coupled)
                displayValue = frequencyToVOct (displayValue, module->centerFormantFreq);

            ParamQuantity::setDisplayValue (displayValue);
        }

        std::string getUnit () override {
            auto module = reinterpret_cast<PulsarModule*> (this->module);

            if (module != nullptr && module->formantMode != PulsarFormantMode::Coupled)
                return " Hz";

            return "V";
        }
    };

    /*
     * Masking mode helpers
     */
    PulsarMaskingMode maskingModeFromParam (float paramVal) {
        switch (static_cast<int> (std::round (paramVal))) {
            default:
            case 0: return PulsarMaskingMode::Burst;
            case 1: return PulsarMaskingMode::Stochastic;
        }
    }

    /*
     * Frequency mode helpers
     */
    PulsarFrequencyMode frequencyModeFromParam (float paramVal) {
        switch (static_cast<int> (std::round (paramVal))) {
            default:
            case 0: return PulsarFrequencyMode::Audio;
            case 1: return PulsarFrequencyMode::LFO;
            case 2: return PulsarFrequencyMode::Triggered;
            case 3: return PulsarFrequencyMode::TriggeredLFO;
        }
    }

    /*
     * Formant mode helpers
     */
    PulsarFormantMode formantModeFromParam (float paramVal) {
        switch (static_cast<int> (std::round (paramVal))) {
            default:
            case 0: return PulsarFormantMode::Coupled;
            case 1: return PulsarFormantMode::AudioRate;
            case 2: return PulsarFormantMode::LFO;
        }
    }

    /*
     * PulsarModule
     */
    PulsarModule::PulsarModule () {
        config (NUM_PARAMS, NUM_INPUTS, NUM_OUTPUTS, NUM_LIGHTS);

        /* Configure parameters */
        // Frequency
        configParam<FrequencyQuantity> (PARAM_FREQUENCY, -4, 6, 0, "Emission frequency", " Hz");
        configParam<FormantQuantity> (PARAM_FORMANT, FormantMinVOct, FormantMaxVOct, 0.f, "Formant", "", 0, 1);

        // Wave shape
        configParam (PARAM_WAVEINDEX, 0.f, WavesCount - 1.f, 0.f, "Wave shape", "", 0, 1, 1);
        configParam (PARAM_CLUSTER, 1.f, 6.f, 1.f, "Cluster", "x", 0, 1);
        configParam (PARAM_WAVESHAPER, 0.f, 1.f, 0.f, "Wave fold", "%", 0, 100);

        // Windowing
        configParam (PARAM_WINDOWINDEX, 0.f, WindowsCount - 1.f, 0.f, "Window shape", "", 0, 1, 1);
        configParam (PARAM_WINDOWSKEW, 0.f, 1.f, .5f, "Window skew", "%", 0, 200, -100);
        configParam (PARAM_WINDOWAMOUNT, 0.f, 1.f, 0.f, "Window amount", "%", 0, 100);

        // Masking parameters
        configParam<BurstCountQuantity> (PARAM_BURSTCOUNT, 0.f, 1.f, 0.f, "", "");
        configParam<BurstCountQuantity> (PARAM_RESTCOUNT, 0.f, 1.f, 0.f, "", "");

        // Overlap parameters
        configParam (PARAM_EDGE_FACTOR, 0.f, 15 / 1000.f, 2 / 1000.f, "Edge factor", " ms", 0, 1000);

        // Mode switches
        configSwitch (PARAM_MASKINGMODE, 0, 1, 0, "Masking mode", { "Burst/Channel", "Probability" });
        configSwitch (PARAM_FREQUENCY_MODE, 0, 3, 0, "Frequency mode", { "Audio rate", "Low frequency", "Triggered audio rate", "Triggered low frequency" });
        configSwitch (PARAM_FORMANT_MODE, 0, 2, 0, "Frequency decoupling", { "Linked", "Decoupled - Audio rate", "Decoupled - Low frequency" });
        configSwitch (PARAM_OVERLAP_MODE, 0, 1, 0, "Overlap mode", { "Off", "On" });

        // CV attenuverters
        configParamAttenuverter (PARAM_FORMANT_CV_ATTEN, "Formant CV attenuverter");
        configParamAttenuverter (PARAM_CLUSTER_CV_ATTEN, "Cluster CV attenuverter");

        configParamAttenuverter (PARAM_WAVEINDEX_CV_ATTEN, "Waveform index CV attenuverter");
        configParamAttenuverter (PARAM_WAVESHAPER_CV_ATTEN, "Waveshaper CV attenuverter");

        configParamAttenuverter (PARAM_WINDOWINDEX_CV_ATTEN, "Window shape CV attenuverter");
        configParamAttenuverter (PARAM_WINDOWSKEW_CV_ATTEN, "Window skew CV attenuverter");
        configParamAttenuverter (PARAM_WINDOWAMOUNT_CV_ATTEN, "Window amount CV attenuverter");

        configParamAttenuverter (PARAM_BURSTCOUNT_CV_ATTEN);
        configParamAttenuverter (PARAM_RESTCOUNT_CV_ATTEN);

        // Settings
        configParam (PARAM_OVERSAMPLE, 1.f, MaxOversample, DefaultOversampleRate, "Oversample", "x", 0, 1);
        configParam (PARAM_CHANNEL_COUNT, 0.f, Constants::MaxPolyphony, 0.f, "Channel count");

        // Disable randomization for relevant params
        getParamQuantity (PARAM_OVERSAMPLE)->randomizeEnabled = false;
        getParamQuantity (PARAM_CHANNEL_COUNT)->randomizeEnabled = false;
        getParamQuantity (PARAM_OVERLAP_MODE)->randomizeEnabled = false;
        getParamQuantity (PARAM_EDGE_FACTOR)->randomizeEnabled = false;

        /* Configure inputs */
        // Frequency CV
        configInput (INPUT_VOCT, "V/Oct");
        configInput (INPUT_FORMANT_CV, "Formant CV");
        configInput (INPUT_CLUSTER_CV, "Cluster CV");

        // Wave shape CV
        configInput (INPUT_WAVEINDEX_CV, "Waveform index CV");
        configInput (INPUT_WAVESHAPER_CV, "Waveshaper CV");

        // Windowing CV
        configInput (INPUT_WINDOWINDEX_CV, "Window shape CV");
        configInput (INPUT_WINDOWSKEW_CV, "Window skew CV");
        configInput (INPUT_WINDOWAMOUNT_CV, "Window amount CV");

        // Masking CV
        configInput (INPUT_BURSTCOUNT_CV);
        configInput (INPUT_RESTCOUNT_CV);
        configInput (INPUT_RESTCOUNT_CV);

        // Misc
        configInput (INPUT_SYNC, "Sync");

        /* Configure outputs */
        configOutput (OUTPUT_MAIN, "Pulsar");
        configOutput (OUTPUT_REST, "Rest");

        /* Initialize */
        curSampleRate = 48'000.f;
        curSampleTime = 1.f / curSampleRate;
    }

    json_t* PulsarModule::dataToJson () {
        auto rootJ = ModuleBase::dataToJson ();

        // State
        json_object_set_new_auto (rootJ, "pulsarEngine", engine);

        // Options
        json_object_set_new_auto (rootJ, "displayColor", displayColor);
        json_object_set_new_auto (rootJ, "displayChannel", displayChannel);

        json_object_set_new_auto (rootJ, "formantFreqDisplayMode", formantFreqDisplayMode);

        json_object_set_new_auto (rootJ, "dcBlockerAudio", dcBlockerAudio);
        json_object_set_new_auto (rootJ, "dcBlockerLFO", dcBlockerLFO);

        return rootJ;
    }

    void PulsarModule::dataFromJson (json_t* rootJ) {
        ModuleBase::dataFromJson (rootJ);

        // State
        json_object_try_get_auto (rootJ, "pulsarEngine", engine);

        // Options
        json_object_try_get_auto (rootJ, "displayColor", displayColor);
        json_object_try_get_auto (rootJ, "displayChannel", displayChannel);

        json_object_try_get_auto (rootJ, "formantFreqDisplayMode", formantFreqDisplayMode);

        json_object_try_get_auto (rootJ, "dcBlockerAudio", dcBlockerAudio);
        json_object_try_get_auto (rootJ, "dcBlockerLFO", dcBlockerLFO);

        // Initialize module
        initializeModule ();
    }

    void PulsarModule::initializeModule () {
        engine.onSampleRateChange (curSampleRate);

        setMaskingMode (maskingModeFromParam (getParam (PARAM_MASKINGMODE)), true);
        setOverlapMode (getParam (PARAM_OVERLAP_MODE) > .5f, true);
        setFrequencyMode (frequencyModeFromParam (getParam (PARAM_FREQUENCY_MODE)), true);
        setFormantMode (formantModeFromParam (getParam (PARAM_FORMANT_MODE)), true);

        updateOversampleRate (true);
        updateParams ();
    }

    void PulsarModule::updateOversampleRate (bool force) {
        auto factor = static_cast<uint8_t> (getParam (PARAM_OVERSAMPLE));
        factor = std::clamp (Math::nextPowerOfTwo (factor), 1_u8, MaxOversample);

        engine.setOversampling (factor, force);
    }

    void PulsarModule::setMaskingMode (PulsarMaskingMode mode, bool force) {
        if (!force && mode == maskingMode)
            return;

        RGBColor buttonColor;
        auto burstCountQuantity = getParamQuantity (PARAM_BURSTCOUNT);
        auto restCountQuantity = getParamQuantity (PARAM_RESTCOUNT);
        switch (mode) {
            default: // Don't allow invalid modes
                return;

            case PulsarMaskingMode::Burst: {
                engine.setMaskingModeBurst ();

                burstCountQuantity->name = "Burst count";
                burstCountQuantity->displayMultiplier = 6;
                burstCountQuantity->displayOffset = 1;

                restCountQuantity->name = "Rest count";
                restCountQuantity->displayMultiplier = 7;
                restCountQuantity->displayOffset = 0;

                inputInfos [INPUT_BURSTCOUNT_CV]->name = "Burst count CV";
                inputInfos [INPUT_RESTCOUNT_CV]->name = "Rest count CV";
                getParamQuantity (PARAM_BURSTCOUNT_CV_ATTEN)->name = "Burst count CV attenuverter";
                getParamQuantity (PARAM_RESTCOUNT_CV_ATTEN)->name = "Rest count CV attenuverter";

                Widgets::setRGBLight (this, LIGHT_MASKINGMODE, rack::componentlibrary::SCHEME_GREEN, ModeLightLevel);

                break;
            }

            case PulsarMaskingMode::Stochastic: {
                engine.setMaskingModeStochastic ();

                burstCountQuantity->name = "Rest probability";
                burstCountQuantity->displayMultiplier = 100;
                burstCountQuantity->displayOffset = 0;

                restCountQuantity->name = "Skip probability";
                restCountQuantity->displayMultiplier = 100;
                restCountQuantity->displayOffset = 0;

                inputInfos [INPUT_BURSTCOUNT_CV]->name = "Rest probability CV";
                inputInfos [INPUT_RESTCOUNT_CV]->name = "Skip probability CV";
                getParamQuantity (PARAM_BURSTCOUNT_CV_ATTEN)->name = "Rest probability CV attenuverter";
                getParamQuantity (PARAM_RESTCOUNT_CV_ATTEN)->name = "Skip probability CV attenuverter";

                Widgets::setRGBLight (this, LIGHT_MASKINGMODE, rack::componentlibrary::SCHEME_BLUE, ModeLightLevel);

                break;
            }
        }

        maskingMode = mode;
    }

    void PulsarModule::setOverlapMode (bool overlap, bool force) {
        if (!force && overlap == overlapMode)
            return;

        overlapMode = overlap;

        engine.setOverlapMode (overlap);
        Widgets::setRGBLight (this, LIGHT_OVERLAPMODE, rack::componentlibrary::SCHEME_GREEN, overlap ? ModeLightLevel : 0.f);
    }

    void PulsarModule::setFrequencyMode (PulsarFrequencyMode mode, bool force) {
        if (!force && mode == frequencyMode)
            return;

        switch (mode) {
            default:
            case PulsarFrequencyMode::Audio: {
                frequencyMode = PulsarFrequencyMode::Audio;
                centerMainFreq = BaseFrequencyAudio;
                engine.setTriggeredMode (false);
                Widgets::setRGBLight (this, LIGHT_FREQUENCYMODE, rack::componentlibrary::SCHEME_GREEN, ModeLightLevel);
                break;
            }

            case PulsarFrequencyMode::LFO: {
                frequencyMode = PulsarFrequencyMode::LFO;
                centerMainFreq = BaseFrequencyLFO;
                engine.setTriggeredMode (false);
                Widgets::setRGBLight (this, LIGHT_FREQUENCYMODE, rack::componentlibrary::SCHEME_BLUE, ModeLightLevel);
                break;
            }

            case PulsarFrequencyMode::Triggered: {
                frequencyMode = PulsarFrequencyMode::Triggered;
                centerMainFreq = BaseFrequencyAudio;
                engine.setTriggeredMode (true);
                Widgets::setRGBLight (this, LIGHT_FREQUENCYMODE, rack::componentlibrary::SCHEME_YELLOW, ModeLightLevel);
                break;
            }

            case PulsarFrequencyMode::TriggeredLFO: {
                frequencyMode = PulsarFrequencyMode::TriggeredLFO;
                centerMainFreq = BaseFrequencyLFO;
                engine.setTriggeredMode (true);
                Widgets::setRGBLight (this, LIGHT_FREQUENCYMODE, rack::componentlibrary::SCHEME_PURPLE, ModeLightLevel);
                break;
            }
        }
    }

    void PulsarModule::setFormantMode (PulsarFormantMode mode, bool force) {
        if (!force && mode == formantMode)
            return;

        switch (mode) {
            default:
            case PulsarFormantMode::Coupled: {
                formantMode = PulsarFormantMode::Coupled;
                centerFormantFreq = BaseFrequencyAudio;
                Widgets::setRGBLight (this, LIGHT_FORMANTMODE, rack::color::BLACK, 0);
                break;
            }

            case PulsarFormantMode::AudioRate: {
                formantMode = PulsarFormantMode::AudioRate;
                centerFormantFreq = BaseFrequencyAudio;
                Widgets::setRGBLight (this, LIGHT_FORMANTMODE, rack::componentlibrary::SCHEME_GREEN, ModeLightLevel);
                break;
            }

            case PulsarFormantMode::LFO: {
                formantMode = PulsarFormantMode::LFO;
                centerFormantFreq = BaseFrequencyLFO;
                Widgets::setRGBLight (this, LIGHT_FORMANTMODE, rack::componentlibrary::SCHEME_BLUE, ModeLightLevel);
                break;
            }
        }
    }

    void PulsarModule::onSampleRateChange (const SampleRateChangeEvent& e) {
        ModuleBase::onSampleRateChange (e);

        curSampleRate = e.sampleRate;
        curSampleTime = e.sampleTime;

        initializeModule ();

        // Clock dividers
        clockOversample = DSP::ClockDivider (static_cast<uint32_t> (e.sampleRate / (48000.f / 128)), rack::random::u32 ());
    }

    void PulsarModule::onReset (const ResetEvent& e) {
        // Options
        displayColor = DisplayColor::createDefault ();
        displayChannel = 0;

        formantFreqDisplayMode = FormantFreqDisplayMode::Auto;

        dcBlockerAudio = true;
        dcBlockerLFO = false;

        // Reset the engine
        new (&engine) PulsarEngine ();

        // Perform the reset twice to ensure everything gets reset properly
        for (int i = 0; i < 2; i++) {
            ModuleBase::onReset (e);
            initializeModule ();
        }
    }

    void PulsarModule::onRandomize (const RandomizeEvent& e) {
        ModuleBase::onRandomize (e);
        initializeModule ();
    }

    FormantFreqDisplayMode PulsarModule::getFormantFreqDisplayMode () const {
        if (formantFreqDisplayMode != FormantFreqDisplayMode::Auto)
            return formantFreqDisplayMode;

        switch (formantMode) {
            default:
            case PulsarFormantMode::Coupled:
                return FormantFreqDisplayMode::RelativeVOct;

            case PulsarFormantMode::AudioRate:
            case PulsarFormantMode::LFO:
                return FormantFreqDisplayMode::AbsoluteFreq;
        }
    }

    uint8_t PulsarModule::getChannelCount () {
        auto channelCount = static_cast<int32_t> (getParam (PARAM_CHANNEL_COUNT));

        // Manually set channel count
        if (channelCount > 0)
            return static_cast<uint8_t> (std::clamp (channelCount, 1, Constants::MaxPolyphony));

        channelCount = 1;
        channelCount = std::max (channelCount, getInputChannels (INPUT_VOCT));
        channelCount = std::max (channelCount, getInputChannels (INPUT_FORMANT_CV));

        return static_cast<uint8_t> (std::clamp (channelCount, 1, Constants::MaxPolyphony));
    }

    void PulsarModule::updateParams () {
        using Math::fpClean;
        using rack::simd::float_4;

        auto maxFreq = curSampleRate / 2.f;

        // Set the whole-engine settings
        setMaskingMode (maskingModeFromParam (getParam (PARAM_MASKINGMODE)));
        setOverlapMode (getParam (PARAM_OVERLAP_MODE) > .5f);
        setFrequencyMode (frequencyModeFromParam (getParam (PARAM_FREQUENCY_MODE)));
        setFormantMode (formantModeFromParam (getParam (PARAM_FORMANT_MODE)));

        auto isLFO = false;
        switch (formantMode) {
            default:
            case PulsarFormantMode::Coupled:
                switch (frequencyMode) {
                    default:
                    case PulsarFrequencyMode::Triggered:
                    case PulsarFrequencyMode::Audio: isLFO = false; break;

                    case PulsarFrequencyMode::TriggeredLFO:
                    case PulsarFrequencyMode::LFO : isLFO = true; break;
                }
                break;

            case PulsarFormantMode::AudioRate: isLFO = false; break;
            case PulsarFormantMode::LFO: isLFO = true; break;
        }
        engine.setDCBlocker (isLFO ? dcBlockerLFO : dcBlockerAudio);

        // Fetch CV attenuverters
        auto formantKnob = AutoAttenuverter<false> (this, PARAM_FORMANT, PARAM_FORMANT_CV_ATTEN, 1, 1);
        auto clusterKnob = AutoAttenuverter (this, PARAM_CLUSTER, PARAM_CLUSTER_CV_ATTEN, 10);

        auto waveIndexKnob = AutoAttenuverter (this, PARAM_WAVEINDEX, PARAM_WAVEINDEX_CV_ATTEN, 10);
        auto waveshaperKnob = AutoAttenuverter (this, PARAM_WAVESHAPER, PARAM_WAVESHAPER_CV_ATTEN, 10);

        auto windowIndexKnob = AutoAttenuverter (this, PARAM_WINDOWINDEX, PARAM_WINDOWINDEX_CV_ATTEN, 10);
        auto windowSkewKnob = AutoAttenuverter (this, PARAM_WINDOWSKEW, PARAM_WINDOWSKEW_CV_ATTEN, 10);
        auto windowAmountKnob = AutoAttenuverter (this, PARAM_WINDOWAMOUNT, PARAM_WINDOWAMOUNT_CV_ATTEN, 10);

        auto burstCountKnob = AutoAttenuverter (this, PARAM_BURSTCOUNT, PARAM_BURSTCOUNT_CV_ATTEN, 10);
        auto restCountKnob = AutoAttenuverter (this, PARAM_RESTCOUNT, PARAM_RESTCOUNT_CV_ATTEN, 10);

        auto channelCount = getChannelCount ();
        setOutputChannels (OUTPUT_MAIN, channelCount);
        setOutputChannels (OUTPUT_REST, channelCount);
        engine.setChannelCount (channelCount);

        for (uint32_t channel = 0; channel < channelCount; channel += SIMDBankSize) {
            // Masking mode
            auto burstCount = burstCountKnob.process (getInputPolySimd<VectorF> (INPUT_BURSTCOUNT_CV, channel));
            auto restCount = restCountKnob.process (getInputPolySimd<VectorF> (INPUT_RESTCOUNT_CV, channel));
            switch (maskingMode) {
                case PulsarMaskingMode::Burst:
                    engine.setMaskingBurst (channel, burstToInt (burstCount * 6) + 1, burstToInt (restCount * 7));
                    break;

                case PulsarMaskingMode::Stochastic:
                    engine.setMaskingStochastic (channel, 1.f - burstCount, 1.f - restCount);
                    break;

                default: break;
            }

            // Calculate the frequencies
            auto vOct = getParam (PARAM_FREQUENCY) + fpClean (getInputPolySimd<VectorF> (INPUT_VOCT, channel));
            auto mainFreq = rack::simd::fmin (voctToFrequency (vOct, VectorF (centerMainFreq)), maxFreq);

            // Emission parameters
            engine.setEmissionFrequency (channel, mainFreq);

            // Pulsar parameters
            auto formantVOct = formantKnob.process (getInputPolySimd<VectorF> (INPUT_FORMANT_CV, channel));
            auto formantCenterFreq = formantMode != PulsarFormantMode::Coupled ? centerFormantFreq : mainFreq;
            auto formantFreq = rack::simd::fmin (voctToFrequency (formantVOct, formantCenterFreq), maxFreq);

            PulsarParametersUpdate pulsarParams { };
            pulsarParams.frequency = formantFreq;
            pulsarParams.cluster = clusterKnob.process (getInputPolySimd<VectorF> (INPUT_CLUSTER_CV, channel));

            pulsarParams.shapeIndex = waveIndexKnob.process (getInputPolySimd<VectorF> (INPUT_WAVEINDEX_CV, channel));
            pulsarParams.shaperAmount = rack::simd::pow (waveshaperKnob.process (getInputPolySimd<VectorF> (INPUT_WAVESHAPER_CV, channel)), 2);

            pulsarParams.windowIndex = windowIndexKnob.process (getInputPolySimd<VectorF> (INPUT_WINDOWINDEX_CV, channel));
            pulsarParams.windowSkew = windowSkewKnob.process (getInputPolySimd<VectorF> (INPUT_WINDOWSKEW_CV, channel));
            pulsarParams.windowAmount = windowAmountKnob.process (getInputPolySimd<VectorF> (INPUT_WINDOWAMOUNT_CV, channel));

            engine.setParams (channel, pulsarParams);
        }
    }

    void PulsarModule::process (const ProcessArgs& args) {
        auto& mainOutput = outputs [OUTPUT_MAIN];
        auto& restOutput = outputs [OUTPUT_REST];

        if (clockOversample.process ())
            updateOversampleRate ();

        // Update parameters
        engine.setActiveOutputs (mainOutput.isConnected (), restOutput.isConnected ());
        updateParams ();

        // Process the engine
        PulsarProcessArgs engineArgs;

        engineArgs.sampleRate = args.sampleRate;
        engineArgs.sampleTime = args.sampleTime;

        engineArgs.edgeFactor = getParam (PARAM_EDGE_FACTOR);

        if (isInputConnected (INPUT_SYNC)) {
            engineArgs.syncEnabled = true;

            if (isInputMonophonic (INPUT_SYNC))
                std::fill_n (engineArgs.syncVoltages, Constants::MaxPolyphony, getInput (INPUT_SYNC));
            else
                readInput (INPUT_SYNC, engineArgs.syncVoltages);
        } else
            engineArgs.syncEnabled = false;

        engineArgs.mainOut = mainOutput.getVoltages ();
        engineArgs.restOut = restOutput.getVoltages ();

        engine.process (engineArgs);
    }
}