// SPDX-License-Identifier: GPL-2.0-or-later
// Build from gx_shimmizita.lv2 with the same LV2 includes as the plugin:
// c++ -std=c++11 -O3 -I../DSP -I. tests/compare.cpp gx_shimmizita.cpp -o compare
// Run ./compare without a host or an audio device. Pass --bench to measure
// CPU time for 256-frame buffers at 48 kHz instead of running the full suite.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>

#include "gx_shimmizita.h"
#include "gx_pluginlv2.h"

namespace shimmizita {
PluginLV2 *plugin(); // generated Faust reference
}

static bool compare(unsigned rate, bool inPlace, bool bench = false)
{
    const LV2_Descriptor *d = lv2_descriptor(0);
    const LV2_Feature *features[] = { nullptr };
    LV2_Handle instance = d->instantiate(d, rate, "./", features);
    if (!instance) return false;
    PluginLV2 *reference = shimmizita::plugin();
    reference->set_samplerate(rate, reference);

    float controls[T60M + 1] = {
        0, 0, 0, 0, .6f, .75f, 1, 1.5f, 250, 4500, -.2f, .6f, 0, 5, 3, 2
    };
    float l[513], r[513], a[513], b[513], refL[513], refR[513];
    float *outL = inPlace ? l : a, *outR = inPlace ? r : b;
    d->connect_port(instance, EFFECTS_INPUT, l);
    d->connect_port(instance, EFFECTS_INPUT1, r);
    d->connect_port(instance, EFFECTS_OUTPUT, outL);
    d->connect_port(instance, EFFECTS_OUTPUT1, outR);
    for (unsigned i = CONTROL; i <= T60M; ++i) {
        d->connect_port(instance, i, &controls[i]);
        reference->connect_ports(i, &controls[i], reference);
    }
    d->activate(instance);
    d->run(instance, 0);

    // Keep a single tail alive through shifts, including the return to zero.
    const unsigned sizes[] = { 1, 127, 128, 129, 256, 513 };
    const float shifts[] = { 0, 5, 0, -4, 3, 0 };
    unsigned buffer = 0;
    bool ok = true;
    double worst = 0;
    for (unsigned s = 0; s < (bench ? 2u : 6u); ++s) {
        controls[SHIFT] = shifts[s];
        controls[DEPTH] = s == 3 ? 0 : .75f;
        controls[MODE] = s < 3 ? -.2f : 1.5f;
        controls[CONTROL] = s == 4 ? 1 : .6f;
        controls[DRYWET] = s == 3 ? .5f : 1;
        double signal = 0, error = 0;
        const unsigned frames = bench ? rate * 8 : rate;
        std::clock_t original = 0, proposed = 0;
        for (unsigned pos = 0; pos < frames;) {
            const unsigned n = bench ? 256 : std::min(frames - pos, sizes[buffer++ % 6]);
            for (unsigned i = 0; i < n; ++i) {
                unsigned k = pos + i;
                l[i] = s == 5 ? 0 : .02 * std::sin(k * .035);
                r[i] = s == 5 ? 0 : .01 * std::cos(k * .051);
                if (k == 0 && s == 0) l[i] += .1f;
            }
            const auto start = bench ? std::clock() : 0;
            reference->stereo_audio(n, l, r, refL, refR, reference);
            const auto middle = bench ? std::clock() : 0;
            d->run(instance, n);
            if (bench) {
                original += middle - start;
                proposed += std::clock() - middle;
            }
            for (unsigned i = 0; i < n; ++i) {
                const double dl = double(outL[i]) - refL[i];
                const double dr = double(outR[i]) - refR[i];
                signal += double(refL[i]) * refL[i] + double(refR[i]) * refR[i];
                error += dl * dl + dr * dr;
            }
            pos += n;
        }
        if (bench) {
            const double scale = 1e6 * 256 / frames / CLOCKS_PER_SEC;
            std::printf("Shift %g, us/block: Faust %.2f, LV2 %.2f\n",
                        shifts[s], scale * original, scale * proposed);
        }
        // Per segment so a loud dry signal cannot hide a different tail.
        if (!(signal > 0 && std::isfinite(signal) && error <= 1e-12 * signal)) {
            std::fprintf(stderr, "%u Hz, segment %u failed (%g / %g)\n", rate, s, error, signal);
            ok = false;
        }
        worst = std::max(worst, error / signal);
    }
    d->deactivate(instance);
    d->cleanup(instance);
    reference->delete_instance(reference);
    std::printf("%u Hz, %s, worst relative RMS %.1f dB\n", rate,
                inPlace ? "in place" : "separate", 10 * std::log10(worst));
    return ok;
}

int main(int argc, char **argv)
{
    const LV2_Descriptor *d = lv2_descriptor(0);
    if (!d || lv2_descriptor(1) || std::strcmp(d->URI, GXPLUGIN_URI "#_shimmizita_"))
        return 1;
    if (argc == 2 && !std::strcmp(argv[1], "--bench"))
        return compare(48000, false, true) ? 0 : 1;
    for (unsigned rate : {8000u, 32000u, 44100u, 48000u, 96000u})
        if (!compare(rate, false) || !compare(rate, true)) return 1;
    return 0;
}
