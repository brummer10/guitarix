// SPDX-License-Identifier: GPL-2.0-or-later
// Block implementation of ../faust/shimmizita.{dsp,inc}.
// Original Guitarix LV2 code by Hermann Meyer, Andreas Degert,
// Pete Shorthose and Steve Poskitt.
#pragma once

#include <algorithm>
#include <cmath>
#include <vector>
#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#include "gx_common.h"
#include "gx_pluginlv2.h"
#include "gx_shimmizita.h"

namespace shimmizita {

class BlockDsp : public PluginLV2 {
    static constexpr unsigned block = 128;
    static constexpr double pi = 3.141592653589793;

    // Immutable tables shared by instances. Construct them during setup.
    struct Tables {
        double wave[65536];
#if defined(__aarch64__) && defined(__ARM_NEON)
        double powers[257];
#endif

        Tables() {
            for (unsigned i = 0; i < 65536; ++i)
                wave[i] = std::sin((2 * pi / 65536) * i);
#if defined(__aarch64__) && defined(__ARM_NEON)
            for (int i = -128; i <= 128; ++i)
                powers[128 + i] = std::exp2(i / 32.0);
#endif
        }
    };

    struct Line {
        std::vector<double> allpass, feedback;
        unsigned apPos, fbPos;
        double decay, shelf, pole, gain, shift, ratio;
        double x1, x2, low, mid, envelope, phase;
        double pitch[65536];

        // The signed remainder can go negative for a large envelope.
        // Match Faust's truncation to int and 16-bit delay addressing.
        double tap(unsigned pos, double delay) const {
            const int whole = int(delay);
            const double frac = delay - whole;
            const unsigned i = pos - whole;
            return pitch[i & 65535] * (1 - frac) + pitch[(i - 1) & 65535] * frac;
        }

        double transpose(unsigned pos, double factor) {
            const double next = (2049 + phase) - factor;
            phase = next - 2048 * std::trunc(next / 2048);
            const double first = tap(pos, phase);
            if (phase >= 1024)
                return first;
            const double mix = phase / 1024;
            return mix * first + (1 - mix) * tap(pos, phase + 2048);
        }
    };

    Line lines[8];
    double bus[8][block], lfo[block];
    const Tables *tables;
    unsigned position, chunk;
    double rate, oscPhase, step, lfoGain, follow, release, alpha, beta;
    const float *ports[T60M + 1] = {};
    float value[T60M + 1] = {};
    bool initialized;

    void clear() {
        position = 0;
        oscPhase = 0;
        for (auto& line : lines) {
            line.apPos = line.fbPos = 0;
            line.x1 = line.x2 = line.low = line.mid = 0;
            line.envelope = line.phase = 0;
            std::fill(line.allpass.begin(), line.allpass.end(), 0.0);
            std::fill(line.feedback.begin(), line.feedback.end(), 0.0);
            std::fill_n(line.pitch, 65536, 0.0);
        }
    }

    void init(unsigned sampleRate) {
        static const Tables shared;
        tables = &shared;
        rate = sampleRate;
        initialized = false;
        // shimmizita_rev_fdn in the natural order of the Hadamard matrix.
        static const double total[] = {
            .153129, .210389, .127837, .256891, .174713, .192303, .125, .219991
        };
        static const double comb[] = {
            .020346, .024421, .031604, .027333, .022904, .029291, .013458, .019123
        };
        chunk = block;
        for (unsigned i = 0; i < 8; ++i) {
            Line& line = lines[i];
            const unsigned n = unsigned(.5 + rate * total[i]);
            const unsigned m = unsigned(.5 + rate * comb[i]);
            line.allpass.resize(m);
            line.feedback.resize(n - m);
            line.decay = (-6.907755278982138 * n) / rate;
            chunk = std::min(chunk, std::min(m, n - m));
        }
        clear();
    }

    void updateControls() {
        bool changed = !initialized;
        for (unsigned i = CONTROL; i <= T60M; ++i) {
            if (value[i] != *ports[i]) {
                value[i] = *ports[i];
                changed = true;
            }
        }
        if (!changed)
            return;
        initialized = true;

        const double cot = 1 / std::tan(pi / rate * value[F1]);
        alpha = (cot - 1) / (1 + cot);
        beta = 1 / (1 + cot);
        const double cosine = std::cos(2 * pi / rate * value[F2]);
        release = std::exp(-(1 / rate / value[ENVELOPE]));
        follow = 6 * (1.0 - value[CONTROL]);
        step = 1 / rate * value[SPEED];
        lfoGain = .5 * value[CONTROL];

        const double mode = value[MODE];
        static const double positive[] = { .5, 1./3, .5, .25, .5, .125, .5, 1./3 };
        static const double negative[] = { .2, -.5, 1./3, -.5, 1./6, -1./3, 1./3, .5 };
        const double *scale = mode < 0 ? negative : positive;
        for (unsigned i = 0; i < 8; ++i) {
            Line& line = lines[i];
            const double g = std::exp(line.decay / value[T60M]);
            const double a = 1 - cosine * (g * g);
            const double b = 1 - g * g;
            const double root = std::sqrt(std::max(0.0, a * a / (b * b) - 1));
            line.shelf = std::exp(line.decay / value[T60DS]) / g - 1;
            line.pole = a / b - root;
            line.gain = g * ((1 + root) - a / b);
            line.shift = (1.0 / 12) * (value[SHIFT] * (1 + mode * scale[i]));
            line.ratio = pitchRatio(.5 * line.shift);
        }
    }

    // Every chunk fits in both delays. Read the old feedback here, then
    // write the same slots after the matrix, with no extra sample latency.
    static void allpass(Line& line, double sign, const float *input, double *out,
                        unsigned count) {
        unsigned ap = line.apPos, fb = line.fbPos;
        const unsigned apSize = line.allpass.size(), fbSize = line.feedback.size();
        for (unsigned i = 0; i < count;) {
            const unsigned n = std::min(count - i, std::min(apSize - ap, fbSize - fb));
            double *__restrict delay = line.allpass.data() + ap;
            const double *__restrict feedback = line.feedback.data() + fb;
            double *__restrict dest = out + i;
            for (unsigned k = 0; k < n; ++k) {
                const double old = delay[k];
                const double v = (input[i + k] + feedback[k]) - sign * old;
                delay[k] = v;
                dest[k] = old + sign * v;
            }
            ap += n;
            fb += n;
            i += n;
            if (ap == apSize) ap = 0;
            if (fb == fbSize) fb = 0;
        }
        line.apPos = ap;
    }

    void matrix(const float *left, const float *right, float *outL, float *outR,
                unsigned count) {
        const double wet = value[DRYWET], dry = 1 - wet;
        for (unsigned k = 0; k < count; ++k) {
            // Eight-point Walsh-Hadamard transform, three butterfly stages.
            const double a = bus[0][k] + bus[1][k], b = bus[0][k] - bus[1][k];
            const double c = bus[2][k] + bus[3][k], d = bus[2][k] - bus[3][k];
            const double e = bus[4][k] + bus[5][k], f = bus[4][k] - bus[5][k];
            const double g = bus[6][k] + bus[7][k], h = bus[6][k] - bus[7][k];
            const double u = a + c, v = b + d, w = a - c, x = b - d;
            const double r = e + g, s = f + h, t = e - g, z = f - h;
            bus[0][k] = u + r;
            bus[1][k] = v + s;
            bus[2][k] = w + t;
            bus[3][k] = x + z;
            bus[4][k] = u - r;
            bus[5][k] = v - s;
            bus[6][k] = w - t;
            bus[7][k] = x - z;
            const double inL = left[k], inR = right[k];
            outL[k] = dry * inL + wet * (bus[0][k] + bus[2][k] + bus[4][k] + bus[6][k]);
            outR[k] = dry * inR + wet * (bus[1][k] + bus[3][k] + bus[5][k] + bus[7][k]);
        }
    }

    enum Path { Centre, Constant, Modulated };

    // Keep an extreme envelope from overflowing exp2 before the
    // floating-point delay is converted to a buffer index.
    static double pitchRatio(double octaves) {
        return std::exp2(std::min(1023.0, octaves));
    }

    void pitchRatios(double *data, unsigned count) const {
        unsigned i = 0;
#if defined(__aarch64__) && defined(__ARM_NEON)
        // Split x into k/32 and a small remainder. Approximate exp(r)
        // for |r| <= ln(2)/64. The degree-six Taylor remainder is below
        // 4e-18 before rounding. Use libm outside the table and for tails.
        for (; i + 1 < count; i += 2) {
            const float64x2_t x = vld1q_f64(data + i);
            if (!(vmaxvq_f64(vabsq_f64(x)) <= 4.0)) {
                data[i] = pitchRatio(data[i]);
                data[i + 1] = pitchRatio(data[i + 1]);
                continue;
            }
            const float64x2_t k = vrndnq_f64(x * 32.0);
            const int64x2_t index = vcvtq_s64_f64(k);
            const float64x2_t base = {
                tables->powers[128 + index[0]], tables->powers[128 + index[1]]
            };
            const float64x2_t r = (x - k * (1.0 / 32)) * 0.6931471805599453;
            const float64x2_t r2 = r * r;
            const float64x2_t even = 1.0 + r2 * (.5 + r2 * (1./24 + r2 * (1./720)));
            const float64x2_t odd = 1.0 + r2 * (1./6 + r2 * (1./120));
            vst1q_f64(data + i, base * (even + r * odd));
        }
#endif
        for (; i < count; ++i)
            data[i] = pitchRatio(data[i]);
    }

    template<Path path>
    void feedback(Line& line, const double *input, unsigned count) {
        double x1 = line.x1, x2 = line.x2, low = line.low, mid = line.mid;
        double env = line.envelope;
        const double mix = value[PSDRYWET], depth = value[DEPTH];
        const unsigned size = line.feedback.size();
        unsigned fb = line.fbPos;
        double filtered[block], ratios[block];
        for (unsigned k = 0; k < count; ++k) {
            low = alpha * low + beta * (x1 + x2);
            mid = line.pole * mid + line.gain * (x1 + line.shelf * low);
            x2 = x1;
            x1 = input[k];

            const double y = 1e-20 + 0.35355339059327373 * mid;
            const double amp = std::abs(y);
            env = release * std::max(amp, env) + (1 - release) * amp;
            if (path == Modulated) {
                filtered[k] = y;
                ratios[k] = line.shift * (.5 + depth * (lfo[k] + follow * env));
                continue;
            }
            const unsigned i = position + k;
            line.pitch[i & 65535] = y;
            double shifted;
            if (path == Centre) {
                // At phase zero the crossfade selects the second tap.
                shifted = line.pitch[(i - 2048) & 65535];
            } else {
                shifted = line.transpose(i, line.ratio);
            }
            line.feedback[fb] = (1 - mix) * y + mix * shifted;
            if (++fb == size) fb = 0;
        }
        if (path == Modulated) {
            // Ratios are independent. Delay reads and writes must stay in
            // sample order, including for negative signed remainders.
            pitchRatios(ratios, count);
            for (unsigned k = 0; k < count; ++k) {
                const unsigned i = position + k;
                line.pitch[i & 65535] = filtered[k];
                const double shifted = line.transpose(i, ratios[k]);
                line.feedback[fb] = (1 - mix) * filtered[k] + mix * shifted;
                if (++fb == size) fb = 0;
            }
        }
        line.x1 = x1;
        line.x2 = x2;
        line.low = low;
        line.mid = mid;
        line.envelope = env;
        line.fbPos = fb;
    }

    void process(unsigned frames, const float *left, const float *right,
                 float *outL, float *outR) {
        updateControls();
        for (unsigned at = 0; at < frames;) {
            const unsigned n = std::min(chunk, frames - at);
            for (unsigned i = 0; i < 8; ++i)
                allpass(lines[i], i & 1 ? -.6 : .6, (i & 1 ? right : left) + at, bus[i], n);
            matrix(left + at, right + at, outL + at, outR + at, n);

            // Advance the oscillator and envelopes even without modulation.
            const bool fixed = value[SHIFT] == 0 || value[DEPTH] == 0;
            for (unsigned k = 0; k < n; ++k) {
                oscPhase += step;
                if (oscPhase >= 1)
                    oscPhase -= 1;
                if (!fixed)
                    lfo[k] = lfoGain * tables->wave[unsigned(65536 * oscPhase) & 65535];
            }
            for (unsigned i = 0; i < 8; ++i) {
                Line& line = lines[i];
                // Previous pitch automation can leave a nonzero phase.
                if (line.shift == 0 && line.phase == 0)
                    feedback<Centre>(line, bus[i], n);
                else if (fixed || line.shift == 0)
                    feedback<Constant>(line, bus[i], n);
                else
                    feedback<Modulated>(line, bus[i], n);
            }
            position += n;
            at += n;
        }
    }

public:
    BlockDsp() : PluginLV2() {
        version = PLUGINLV2_VERSION;
        id = "shimmizita";
        name = "?shimmizita";
        set_samplerate = [](uint32_t rate, PluginLV2 *p) {
            static_cast<BlockDsp*>(p)->init(rate);
        };
        connect_ports = [](uint32_t port, void *data, PluginLV2 *p) {
            if (port >= CONTROL && port <= T60M)
                static_cast<BlockDsp*>(p)->ports[port] = static_cast<float*>(data);
        };
        stereo_audio = [](int n, float *l, float *r, float *outL, float *outR, PluginLV2 *p) {
            static_cast<BlockDsp*>(p)->process(n, l, r, outL, outR);
        };
        clear_state = [](PluginLV2 *p) { static_cast<BlockDsp*>(p)->clear(); };
        delete_instance = [](PluginLV2 *p) { delete static_cast<BlockDsp*>(p); };
    }
};

} // namespace shimmizita
