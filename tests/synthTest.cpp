// SPDX-FileCopyrightText: Ben Briedis
// SPDX-License-Identifier: Apache-2.0

// The synth without JACK: feed it UMP, render, and measure what comes out.

#include "synth.hpp"

#include <cmath>
#include <cstdio>
#include <vector>

namespace {

int failures = 0;

void check(bool ok, const char* what)
{
    std::printf("  [%s] %s\n", ok ? " ok " : "FAIL", what);
    if (!ok) ++failures;
}

constexpr double kRate = 48000.0;

// MIDI 2.0 Note On, group 0, with or without a Pitch 7.9 attribute.
void noteOn(Synth& s, int ch, int key, double pitch = -1.0, uint16_t vel = 0xC000)
{
    const bool exact = pitch >= 0.0;
    uint32_t w[2] = {
        0x40900000u | uint32_t(ch) << 16 | uint32_t(key) << 8 | (exact ? 0x03u : 0x00u),
        uint32_t(vel) << 16 | (exact ? uint32_t(std::lround(pitch * 512.0)) : 0u),
    };
    s.handleUmp(w, 2);
}

void noteOff(Synth& s, int ch, int key)
{
    uint32_t w[2] = {0x40800000u | uint32_t(ch) << 16 | uint32_t(key) << 8, 0};
    s.handleUmp(w, 2);
}

std::vector<float> render(Synth& s, int n)
{
    std::vector<float> l(n), r(n);
    s.render(l.data(), r.data(), n);
    return l;
}

// Frequency from rising zero crossings, skipping the attack.
double frequency(const std::vector<float>& x)
{
    int first = -1, last = -1, crossings = 0;
    for (size_t i = 1000; i < x.size(); ++i)
        if (x[i - 1] <= 0.0f && x[i] > 0.0f) {
            if (first < 0) first = int(i); else ++crossings;
            last = int(i);
        }
    return crossings > 0 ? crossings * kRate / (last - first) : 0.0;
}

bool near(double a, double b, double tol) { return std::fabs(a - b) <= tol; }

double hz(double note) { return 440.0 * std::exp2((note - 69.0) / 12.0); }

} // namespace

int main()
{
    std::printf("midi2synth\n");
    {
        Synth s(kRate);
        noteOn(s, 0, 69);
        check(near(frequency(render(s, 48000)), 440.0, 0.5), "a plain Note On plays its key (A4, 440 Hz)");
    }
    {
        Synth s(kRate);
        noteOn(s, 0, 64, 64.25);
        check(near(frequency(render(s, 48000)), hz(64.25), 0.5), "Pitch 7.9 plays the exact pitch (E4 +25 cents)");
    }
    {
        // 17-EDO step 5 above C4, as Luvie sends it: the nearest key, the exact pitch.
        const double p = 60.0 + 5 * 12.0 / 17.0;
        Synth s(kRate);
        noteOn(s, 0, int(std::lround(p)), p);
        check(near(frequency(render(s, 48000)), hz(p), 0.5), "a 17-EDO step");
    }
    {
        Synth s(kRate);
        noteOn(s, 0, 69);
        render(s, 4800);
        noteOff(s, 0, 69);
        render(s, 48000);   // 1 s, well past the damper
        const auto tail = render(s, 480);
        double peak = 0.0;
        for (float v : tail) peak = std::fmax(peak, std::fabs(v));
        check(peak < 1e-6 && s.activeVoices() == 0, "a Note Off releases to silence");
    }
    {
        // Two notes on one key, as two different exact pitches, are two notes only
        // if their keys differ (Luvie moves the second to a free key). The same key
        // again restarts the note.
        Synth s(kRate);
        noteOn(s, 0, 60, 60.0);
        noteOn(s, 0, 61, 60.5);
        check(s.activeVoices() == 2, "two keys, two voices");
        noteOn(s, 0, 60, 60.0);
        check(s.activeVoices() == 2, "the same key again restarts its voice");
        noteOff(s, 0, 61);
        render(s, 48000);
        check(s.activeVoices() == 1, "a Note Off ends only its own key's note");
    }
    {
        Synth s(kRate);
        uint32_t m1 = 0x20903C64u;   // MIDI 1.0 in UMP: Note On ch1, C4, vel 100
        s.handleUmp(&m1, 1);
        check(near(frequency(render(s, 48000)), hz(60.0), 0.5), "a MIDI 1.0 Note On carried in UMP");
    }
    {
        Synth s(kRate);
        noteOn(s, 0, 69);
        uint32_t bend[2] = {0x40E00000u, 0xFFFFFFFFu};   // full up, default range 2
        s.handleUmp(bend, 2);
        check(near(frequency(render(s, 48000)), hz(71.0), 1.0), "pitch bend, +2 semitones at full");
        uint32_t range[2] = {0x40200000u, 12u << 25};    // RPN 0: 12 semitones
        s.handleUmp(range, 2);
        check(near(frequency(render(s, 48000)), hz(81.0), 2.0), "bend range from RPN 0");
    }
    {
        // Piano-like: a held note dies away by itself, a high one sooner.
        Synth lo(kRate), hi(kRate);
        noteOn(lo, 0, 36);
        noteOn(hi, 0, 96);
        auto peak = [](const std::vector<float>& x) {
            double p = 0.0;
            for (float v : x) p = std::fmax(p, std::fabs(v));
            return p;
        };
        const double lo0 = peak(render(lo, 4800)), hi0 = peak(render(hi, 4800));
        render(lo, 48000); render(hi, 48000);
        const double lo1 = peak(render(lo, 4800)), hi1 = peak(render(hi, 4800));
        check(lo1 < lo0 && hi1 < hi0, "a held note dies away");
        check(hi1 / hi0 < lo1 / lo0, "a high note dies away sooner than a low one");
        Synth soft(kRate), hard(kRate);
        noteOn(soft, 0, 60, -1.0, 0x3000);
        noteOn(hard, 0, 60, -1.0, 0xFFFF);
        check(peak(render(soft, 4800)) < peak(render(hard, 4800)), "a softer note is quieter");
    }
    {
        Synth s(kRate);
        for (int k = 0; k < Synth::kVoices + 8; ++k) noteOn(s, 0, 30 + k);
        check(s.activeVoices() == Synth::kVoices, "more notes than voices: the oldest are taken");
        uint32_t off[2] = {0x40B07800u, 0};               // CC 120, All Sound Off
        s.handleUmp(off, 2);
        check(s.activeVoices() == 0, "All Sound Off");
    }
    {
        Synth s(kRate);
        uint32_t junk[5] = {0x00000000u, 0x30010000u, 0x12345678u, 0x40900000u | 69u << 8, 0x80000000u};
        s.handleUmp(junk, 5);   // a NOOP, a two-word SysEx 7 packet, then a Note On
        check(s.activeVoices() == 1, "other message types are skipped by their length");
        uint32_t cut = 0x40904500u;
        s.handleUmp(&cut, 1);   // half a packet
        check(s.activeVoices() == 1, "a truncated packet is dropped");
    }

    std::printf(failures ? "%d FAILED\n" : "all passed\n", failures);
    return failures ? 1 : 0;
}
