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

#include "Wavetable.hpp"

#include "../Math.hpp"

namespace OuroborosModules::DSP {
    /*
     * WavetableSampler
     */
    void WavetableSampler::sampleRange (float* outSamples, uint32_t firstSample, uint32_t sampleCount) const {
        assert (sampleIndex < waveLength);
        assert (sampleCount > 1 && sampleCount < waveLength);

        auto waveLen = waveLength + WavetableInterpolators::MaxSampleCount;
        if (firstSample + sampleCount < waveLen)
            std::copy (samples + firstSample, samples + firstSample + sampleCount, outSamples);
        else {
            std::copy_n (samples + firstSample, waveLength - firstSample, outSamples);
            auto remainder = sampleCount - (waveLength - firstSample);
            std::copy_n (samples, remainder, outSamples);
        }
    }

    /*
     * Wavetable
     */
    WavetableSampler Wavetable::getSampler (uint32_t frameIndex, uint32_t octave) const {
        assert (frameIndex < frameCount);
        assert (octave < octaves);

        auto sampleInfo = WavetableSampler ();

        sampleInfo.waveLength = waveLength;

        auto waveLen = waveLength + WavetableInterpolators::MaxSampleCount;
        auto waveOffs = octave * frameCount * waveLen +
                        frameIndex * waveLen;
        sampleInfo.samples = samples.data () + waveOffs;

        return sampleInfo;
    }

    float Wavetable::sample (uint32_t frameIndex, uint32_t sampleIndex, uint32_t octave) const {
        return getSampler (frameIndex, octave).sample (sampleIndex);
    }

    void Wavetable::sampleRange (
        float* outSamples,
        uint32_t firstSample, uint32_t sampleCount,
        uint32_t frameIndex, uint32_t octave
    ) const {
        getSampler (frameIndex, octave).sampleRange (outSamples, firstSample, sampleCount);
    }

    static float calculatePeak (const float* samples, uint32_t sampleCount) {
        using VectorF = rack::simd::float_4;

        auto maxSIMD = (sampleCount / VectorF::size) * VectorF::size;
        auto accumVec = VectorF (0);
        for (uint32_t sampleIdx = 0; sampleIdx < maxSIMD; sampleIdx += VectorF::size)
            accumVec = rack::simd::fmax (accumVec, rack::simd::abs (VectorF::load (samples + sampleIdx)));

        auto accum = 0;
        for (uint32_t sampleIdx = maxSIMD; sampleIdx < sampleCount; sampleIdx++)
            accum = rack::simd::fmax (accum, rack::simd::abs (samples [sampleIdx]));

        return Math::hsum (accumVec) + accum;
    }

    template<bool applySigmaApprox>
    static void generateMipmap (const float* inputFFT, float* fftWorkspace, uint32_t waveLength, uint32_t maxHarmonic, float p) {
        using VectorF = rack::simd::float_4;

        // Zero-fill the workspace above the max harmonic
        std::fill (fftWorkspace + 2 * (maxHarmonic + 1), fftWorkspace + 2 * waveLength, 0.f);
        fftWorkspace [0] = inputFFT [0];
        fftWorkspace [1] = 0.;

        fftWorkspace += 2;
        inputFFT += 2;

        auto invN = VectorF (1.f / maxHarmonic);
        for (uint32_t bin = 1; bin <= maxHarmonic + 1; bin += VectorF::size / 2) {
            auto binVec = VectorF (bin - 1, bin - 1, bin, bin);
            VectorF scale;
            if constexpr (applySigmaApprox)
                scale = rack::simd::pow (rack::dsp::sinc (binVec * invN), p);
            else
                scale = 1.f;
            scale &= binVec < maxHarmonic;

            auto bins = VectorF::load (inputFFT);
            bins *= scale;
            bins.store (fftWorkspace);

            inputFFT += VectorF::size;
            fftWorkspace += VectorF::size;
        }
    }

    bool Wavetable::setSamples (const float* newSamples, uint32_t waveLength, uint32_t frameCount, uint32_t maxOctaves, bool removeDC, bool applySigmaApprox) {
        using rack::dsp::RealFFT;
        using VectorF = rack::simd::float_4;

        static constexpr auto InterpSamples = WavetableInterpolators::MaxSampleCount;
        static constexpr float minVal = .000001f; // -120 dB

        assert (newSamples != nullptr);
        assert (waveLength > 0);
        assert (waveLength % 32 == 0);
        assert (frameCount > 0);

        if (newSamples == nullptr ||
            waveLength < 1 || (waveLength % 32) != 0 ||
            frameCount < 1
        ) {
            return false;
        }

        // Calculate frame FFTs, max harmonics and octave count
        RealFFT fft (waveLength);
        auto inSpace = new float [waveLength] ();

        std::vector<float> framePeaks (frameCount);
        std::vector<float*> fftFrames = { };

        uint32_t allMaxHarmonics = 1u;
        for (uint32_t frameIdx = 0; frameIdx < frameCount; frameIdx++) {
            auto frameFFT = new float [2 * waveLength] ();
            fftFrames.emplace_back (frameFFT);

            // Calculate peaks
            framePeaks.push_back (calculatePeak (newSamples + waveLength * frameIdx, waveLength));

            // Compute the frame's FFT
            for (uint32_t j = 0; j < waveLength; j++)
                inSpace [j] = newSamples [waveLength * frameIdx + j] / waveLength;
            fft.rfft (inSpace, frameFFT);

            // Remove highest harmonic and DC.
            if (removeDC)
                frameFFT [0] = 0.f;
            frameFFT [1] = 0.f;

            // Find the highest harmonic
            auto maxHarmonic = waveLength >> 1;
            while ((fabs (frameFFT [2 * maxHarmonic]) + abs (frameFFT [2 * maxHarmonic + 1]) < minVal) &&
                   maxHarmonic > 0) {
                maxHarmonic--;
            }

            allMaxHarmonics = std::max (maxHarmonic, allMaxHarmonics);
        }

        // Calculate info
        auto totalWaveLen = waveLength + InterpSamples;

        // Resize arrays
        samples.clear ();
        samples.reserve (totalWaveLen * maxOctaves);

        // Generate octaves
        auto fftWorkspace = new float [2 * waveLength + VectorF::size] ();
        auto fftOutput = new float [waveLength] ();

        auto octave = 0u;
        auto maxHarmonic = allMaxHarmonics;
        while (maxHarmonic) {
            for (uint32_t frameIdx = 0; frameIdx < frameCount; frameIdx++) {
                auto frameFFT = fftFrames [frameIdx];

                if (applySigmaApprox)
                    generateMipmap<true> (frameFFT, fftWorkspace, waveLength, maxHarmonic, 1.);
                else
                    generateMipmap<false> (frameFFT, fftWorkspace, waveLength, maxHarmonic, 1.);

                // Reverse FFT
                fft.irfft (fftWorkspace, fftOutput);

                // Copy the samples
                samples.insert (samples.end (), fftOutput, fftOutput + waveLength);
                samples.insert (samples.end (), fftOutput, fftOutput + InterpSamples);
            }

            // Octave cut
            maxHarmonic >>= 1;
            octave++;
        }

        // Shrink the samples array
        samples.shrink_to_fit ();

        delete [] fftWorkspace;
        delete [] inSpace;
        for (auto fftFrame : fftFrames) {
            if (fftFrame != nullptr)
                delete [] fftFrame;
        }

        // Store the wavetable info
        this->waveLength = waveLength;
        this->frameCount = frameCount;
        this->octaves = octave;
        this->baseHarmonics = allMaxHarmonics;

        return true;
    }
}