/*
 *  OuroborosModules
 *  Copyright (C) 2016-2026 VCV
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

#include "../PluginDef.hpp"

namespace OuroborosModules::DSP {
    /** Simple radix-2 Cooley-Tukey FFT. n must be a power of 2. */
    template<typename T>
    void fft (std::complex<T>* x, int n, bool inverse = false) {
        // Bit reversal permutation
        for (int i = 1, j = 0; i < n; i++) {
            int bit = n >> 1;

            for (; j & bit; bit >>= 1)
                j ^= bit;

            j ^= bit;

            if (i < j)
                std::swap (x [i], x [j]);
        }

        // Cooley-Tukey butterflies
        for (int len = 2; len <= n; len <<= 1) {
            T ang = (inverse ? 1 : -1) * 2 * M_PI / len;
            std::complex<T> wn (std::cos (ang), std::sin (ang));

            for (int i = 0; i < n; i += len) {
                std::complex<T> w (1);

                for (int j = 0; j < len / 2; j++) {
                    std::complex<T> u = x [i + j];
                    std::complex<T> v = x [i + j + len / 2] * w;
                    x [i + j] = u + v;
                    x [i + j + len / 2] = u - v;
                    w *= wn;
                }
            }
        }

        if (inverse) {
            for (int i = 0; i < n; i++)
                x [i] /= T (n);
        }
    }


    template<typename T>
    inline T blackmanHarris (T p) {
        return
          + T (.35875f)
          - T (.48829f) * rack::simd::cos (T (2 * M_PI) * p)
          + T (.14128f) * rack::simd::cos (T (4 * M_PI) * p)
          - T (.01168f) * rack::simd::cos (T (6 * M_PI) * p);
    }

    /** Computes the minimum-phase bandlimited step (minBLEP), an impulse step response that rises from 0 to 1.
     *  Z: number of zero-crossings on each side of the original symmetric sync signal
     *  O: oversample factor
     *  output: must be length `(2 * Z) * O`.
     *
     *  Algorithm from "Hard Sync Without Aliasing" by Eli Brandt (2001).
     *  https://www.cs.cmu.edu/~eli/papers/icmc01-hardsync.pdf
     */
    inline void minBlepImpulse (int z, int o, float* output) {
        // Symmetric sinc impulse with `z` zero-crossings on each side
        int n = 2 * z * o;
        std::complex<double>* x = new std::complex<double> [n];
        for (int i = 0; i < n; i++) {
            double p = (double) i / o - z;
            x [i] = (p == 0.0) ? 1.0 : std::sin (M_PI * p) / (M_PI * p);
        }

        // Apply window
        for (int i = 0; i < n; i++)
            x [i] *= blackmanHarris (i / (double) (n - 1));

#if 1
        // Reconstruct impulse response with minimum phase
        fft (x, n);

        // Take log of magnitude and set phase to zero.
        // Limit frequency bin to e^-10
        for (int i = 0; i < n; i++)
            x [i] = std::log (std::abs (x [i]));

        // Transform to cepstral domain.
        fft (x, n, true);

        // Apply minimum-phase window in cepstral domain
        // Double positive quefrencies, zero negative quefrencies
        for (int i = 1; i < n / 2; i++)
            x [i] *= 2.0;

        for (int i = n / 2; i < n; i++)
            x [i] = 0.0;

        // Transform back to frequency domain
        fft (x, n);

        // Take complex exponential of each bin
        for (int i = 0; i < n; i++)
            x [i] = std::exp (x [i]);

        // Transform to time domain
        fft (x, n, true);
#endif

        // Integrate. First sample x[0] should be 0.
        double total = 0.0;
        for (int i = 0; i < n; i++) {
            output [i] = total;
            total += x [i].real () / o;
        }

        // Renormalize so last virtual sample x[n] should be exactly 1
        for (int i = 0; i < n; i++)
            output [i] /= total;

        delete [] x;
    }


    /** Holds a precomputed minBLEP impulse response, reordered to efficiently insert into an audio buffer.
     */
    template<int Z, int O>
    struct MinBlep {
        /** Reordered impulse response for linear interpolation, minus 1.0.
         *  Z dimension has +4 padding at end for SIMD and o+1 wrap.
         */
        float impulseReordered [O] [2 * Z + 4] = { };
        float rampReordered [O] [2 * Z + 4] = { };

        MinBlep () {
            float impulse [2 * Z * O];
            minBlepImpulse (Z, O, impulse);

            // Subtract 1 so our step impulse goes from -1 to 0.
            for (int i = 0; i < 2 * Z * O; i++)
                impulse [i] -= 1.f;

            // Integrate minBLEP to obtain minBLAMP
            float ramp [2 * Z * O];
            double total = 0.0;
            for (int i = 0; i < 2 * Z * O; i++) {
                ramp [i] = total;
                total += impulse [i] / O;
            }

            // Subtract ideal ramp so ramp[0] and the virtual ramp[n] are 0
            for (int i = 0; i < 2 * Z * O; i++)
                ramp [i] -= (float) i / (2 * Z * O) * total;

            // Transpose samples by making z values contiguous for each o
            for (int o = 0; o < O; o++) {
                for (int z = 0; z < 2 * Z; z++)
                    impulseReordered [o] [z] = impulse [z * O + o];
            }

            for (int o = 0; o < O; o++) {
                for (int z = 0; z < 2 * Z; z++)
                    rampReordered [o] [z] = ramp [z * O + o];
            }
        }

        /** Places a discontinuity at 0 < subsample <= 1 relative to the current frame.
         *  `out` must have enough space to write 2*Z floats, spaced by `stride` floats.
         *  `subsample` is the subsample position to insert a discontinuity of `magnitude`.
         *  For example if a square wave will jump from 1 to -1 in 0.1 frames, use insertDiscontinuity(out, 1, 0.1f, -2.f).
         *
         *  Note: In the deprecated MinBlepGenerator, `subsample` was in the range (-1, 0], so add 1 to subsample if updating to MinBlep.
         */
        void insertDiscontinuity (float subsample, float magnitude, float* out, int stride = 1) const {
            insert (impulseReordered, subsample, magnitude, out, stride);
        }

        void insertSlopeDiscontinuity (float subsample, float magnitude, float* out, int stride = 1) const {
            insert (rampReordered, subsample, magnitude, out, stride);
        }

      private:
        void insert (const float table [O] [2 * Z + 4], float subsample, float magnitude, float* out, int stride = 1) const {
            if (!(0.f < subsample && subsample <= 1.f))
                return;

            // Calculate impulse array index and fractional part
            float t = (1.f - subsample) * O;
            int o = (int) t;
            t -= o;

            // For each zero crossing, linearly interpolate impulse response from oversample points
            for (int z = 0; z < 2 * Z; z += 4) {
                using rack::simd::float_4;

                float_4 y1 = float_4::load (&table [o] [z]);
                int o2 = (o + 1) % O;
                int z2 = z + (o + 1) / O;
                float_4 y2 = float_4::load (&table [o2] [z2]);
                float_4 y = y1 + t * (y2 - y1);
                y *= magnitude;

                // Write all 4 samples to buffer
                for (int zi = 0; zi < 4; zi++)
                    out [(z + zi) * stride] += y [zi];
            }
        }
    };


    /** Buffer that allows reading/writing up to N future elements contiguously.
     */
    template<int N, typename T>
    struct MinBlepBuffer {
        T buffer [2 * N] = {};
        int32_t bufferIndex = 0;

        T* startData () {
            return &buffer [bufferIndex];
        }

        void reset () {
            std::fill (std::begin (buffer), std::end (buffer), T (0));
        }

        /** Returns the current element and advances the buffer.
         */
        T shift () {
            T v = buffer [bufferIndex];
            bufferIndex++;

            if (bufferIndex >= N) {
                // Move second half of buffer to beginning
                std::memcpy (buffer, buffer + N, N * sizeof (T));
                std::memset (buffer + N, 0, N * sizeof (T));
                bufferIndex = 0;
            }

            return v;
        }

        /** Copies `n` elements to `out` and advances the buffer.
         */
        void shiftBuffer (T* out, size_t n) {
            std::memcpy (out, buffer + bufferIndex, n * sizeof (T));
            bufferIndex += n;

            if (bufferIndex >= N) {
                std::memcpy (buffer, buffer + N, N * sizeof (T));
                std::memset (buffer + N, 0, N * sizeof (T));
                bufferIndex = 0;
            }
        }
    };
}