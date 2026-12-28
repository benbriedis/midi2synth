// SPDX-FileCopyrightText: Ben Briedis
// SPDX-License-Identifier: Apache-2.0

#include "synth.hpp"
#include "ump.hpp"

#include <algorithm>
#include <cmath>

namespace {

constexpr double kAttackSeconds  = 0.002;   // the hammer: fast, but no click
constexpr double kReleaseSeconds = 0.060;   // the damper: time to fall to 1/e
constexpr double kBrightSeconds  = 0.350;   // how fast the strike's brightness fades
constexpr double kVoiceGain      = 0.22;
constexpr double kSilent         = 1e-4;    // a voice this quiet is finished

// How long a held note rings (time to fall to 1/e): about 3 s two octaves below
// middle C, halving every two octaves up, as a piano's strings do.
inline double ringSeconds(double note)
{
    return std::clamp(3.0 * std::exp2(-(note - 36.0) / 24.0), 0.25, 4.0);
}

// The per-sample multiplier that makes a level fall to 1/e in `seconds`.
inline double fallPerSample(double seconds, double rate) { return std::exp(-1.0 / (seconds * rate)); }

// PolyBLEP: the correction that takes the corners off a naive step so it does not
// alias. t is the phase (0..1), dt the phase advance per sample.
inline double polyBlep(double t, double dt)
{
    if (t < dt)       { t /= dt;             return t + t - t * t - 1.0; }
    if (t > 1.0 - dt) { t = (t - 1.0) / dt;  return t * t + t + t + 1.0; }
    return 0.0;
}

inline double noteToHz(double note) { return 440.0 * std::exp2((note - 69.0) / 12.0); }

} // namespace

Synth::Synth(double sampleRate)
    : sampleRate_(sampleRate),
      attackStep_(1.0 / (kAttackSeconds * sampleRate)),
      releaseMul_(fallPerSample(kReleaseSeconds, sampleRate)),
      brightMul_(fallPerSample(kBrightSeconds, sampleRate))
{
}

void Synth::handleUmp(const uint32_t* words, int count)
{
    int i = 0;
    while (i < count) {
        const uint32_t w0 = words[i];
        const int len = ump::packetWords(w0);
        if (i + len > count) break;                 // a truncated packet: drop it
        switch (ump::messageType(w0)) {
        case ump::kMidi2Voice: handleMidi2(w0, words[i + 1]); break;
        case ump::kMidi1Voice: handleMidi1(w0);               break;
        default: break;                             // utility, SysEx, stream, ...
        }
        i += len;
    }
}

void Synth::handleMidi2(uint32_t w0, uint32_t w1)
{
    const uint8_t grp = ump::group(w0), ch = ump::channel(w0);
    switch (ump::opcode(w0)) {
    case ump::kNoteOn: {
        const uint8_t key  = ump::byte2(w0);
        const double  vel  = (w1 >> 16) / 65535.0;
        const bool    exact = ump::byte3(w0) == ump::kAttrPitch79;
        const double  pitch = exact ? ump::pitch79ToNote(uint16_t(w1 & 0xFFFF)) : key;
        // MIDI 2.0 does not make velocity 0 a Note Off, but a translator from MIDI
        // 1.0 may have left one; a silent note is no use, so treat it as one.
        if ((w1 >> 16) == 0) noteOff(grp, ch, key);
        else                 noteOn(grp, ch, key, pitch, vel, exact);
        break;
    }
    case ump::kNoteOff:
        noteOff(grp, ch, ump::byte2(w0));
        break;
    case ump::kControlChange: {
        const uint8_t index = ump::byte2(w0);
        if (index == 120)      allSoundOff();
        else if (index == 123) allNotesOff(grp, ch);
        break;
    }
    case ump::kPitchBend:
        setBend(grp, ch, ump::bend32ToUnit(w1));
        break;
    case ump::kRegisteredCtl:
        // RPN 0/0, Pitch Bend Sensitivity: semitones in the top 7 bits of the
        // data, cents in the next 7 (the MIDI 1.0 data entry MSB and LSB).
        if (ump::byte3(w0) == 0 && ump::byte2(w0) == 0)
            setBendRange(grp, ch, (w1 >> 25) + ((w1 >> 18) & 0x7F) / 100.0);
        break;
    default:
        break;
    }
}

void Synth::handleMidi1(uint32_t w0)
{
    const uint8_t grp = ump::group(w0), ch = ump::channel(w0);
    const uint8_t d1 = uint8_t((w0 >> 8) & 0x7F), d2 = uint8_t(w0 & 0x7F);
    Channel& c = chan(grp, ch);
    switch (ump::opcode(w0)) {
    case 0x9:
        if (d2 == 0) noteOff(grp, ch, d1);
        else         noteOn(grp, ch, d1, d1, d2 / 127.0, false);
        break;
    case 0x8:
        noteOff(grp, ch, d1);
        break;
    case 0xB:
        if (d1 == 120)      allSoundOff();
        else if (d1 == 123) allNotesOff(grp, ch);
        else if (d1 == 101) c.rpnMsb = d2;
        else if (d1 == 100) c.rpnLsb = d2;
        else if (d1 == 6 && c.rpnMsb == 0 && c.rpnLsb == 0) setBendRange(grp, ch, d2);
        break;
    case 0xE:
        setBend(grp, ch, ((d2 << 7 | d1) - 8192) / 8192.0);
        break;
    default:
        break;
    }
}

void Synth::noteOn(uint8_t grp, uint8_t ch, uint8_t key, double pitch, double vel, bool exact)
{
    // The same key again on the same channel restarts its note rather than
    // stacking a second one that its Note Off could not tell apart.
    Voice* v = nullptr;
    for (auto& cand : voices_)
        if (cand.active && cand.group == grp && cand.channel == ch && cand.key == key) { v = &cand; break; }
    if (!v)
        for (auto& cand : voices_)
            if (!cand.active) { v = &cand; break; }
    if (!v) {
        // Out of voices: take the oldest released one, else the oldest.
        Voice* oldest = nullptr;
        for (auto& cand : voices_) {
            const bool better = !oldest || (cand.released && !oldest->released) ||
                                (cand.released == oldest->released && cand.started < oldest->started);
            if (better) oldest = &cand;
        }
        v = oldest;
        emit({SynthEvent::Kind::Stolen, v->group, v->channel, v->key, v->pitch, 0.0, false});
    }
    const bool restart = v->active && v->group == grp && v->channel == ch && v->key == key;
    v->active   = true;
    v->released = false;
    v->group    = grp;
    v->channel  = ch;
    v->key      = key;
    v->pitch    = pitch;
    // Softer notes are quieter and duller, as on a piano.
    v->velocity = vel;
    v->gain     = kVoiceGain * (0.15 + 0.85 * vel * vel);
    v->decayMul = fallPerSample(ringSeconds(pitch), sampleRate_);
    v->bright   = 1.0;
    v->attacking = true;
    v->started  = ++counter_;
    if (!restart) { v->phase = 0.0; v->level = 0.0; v->lp1 = v->lp2 = 0.0; }
    emit({SynthEvent::Kind::NoteOn, grp, ch, key, pitch, vel, exact});
}

void Synth::noteOff(uint8_t grp, uint8_t ch, uint8_t key)
{
    for (auto& v : voices_)
        if (v.active && !v.released && v.group == grp && v.channel == ch && v.key == key) {
            v.released = true;
            emit({SynthEvent::Kind::NoteOff, grp, ch, key, v.pitch, 0.0, false});
        }
}

void Synth::allNotesOff(uint8_t grp, uint8_t ch)
{
    for (auto& v : voices_)
        if (v.active && v.group == grp && v.channel == ch) v.released = true;
    emit({SynthEvent::Kind::AllOff, grp, ch, 0, 0.0, 0.0, false});
}

void Synth::allSoundOff()
{
    for (auto& v : voices_) v = Voice{};
    emit({SynthEvent::Kind::AllOff, 0xFF, 0xFF, 0, 0.0, 0.0, false});
}

void Synth::setBend(uint8_t grp, uint8_t ch, double unit)
{
    chan(grp, ch).bend = unit;
    emit({SynthEvent::Kind::PitchBend, grp, ch, 0, 0.0, unit, false});
}

void Synth::setBendRange(uint8_t grp, uint8_t ch, double semitones)
{
    chan(grp, ch).bendRange = semitones;
    emit({SynthEvent::Kind::BendRange, grp, ch, 0, semitones, 0.0, false});
}

int Synth::activeVoices() const
{
    int n = 0;
    for (const auto& v : voices_) n += v.active;
    return n;
}

void Synth::render(float* left, float* right, int n)
{
    for (int i = 0; i < n; ++i) left[i] = 0.0f;

    constexpr int kCoefEvery = 16;   // the filter is retuned every 16 samples
    for (auto& v : voices_) {
        if (!v.active) continue;
        const Channel& c = chan(v.group, v.channel);
        const double hz = noteToHz(v.pitch + c.bend * c.bendRange);
        const double dt = std::fmin(hz / sampleRate_, 0.5);
        double g = 0.0, k = 1.2;     // filter coefficient and damping (gently resonant)
        for (int i = 0; i < n; ++i) {
            // Envelope: a short rise, then dying away while held, damped when let go.
            if (v.attacking) {
                v.level += attackStep_;
                if (v.level >= 1.0) { v.level = 1.0; v.attacking = false; }
            } else {
                v.level *= v.released ? releaseMul_ : v.decayMul;
            }
            if (!v.attacking && v.level < kSilent) { v.active = false; break; }

            // Low-pass cutoff: from a few harmonics up to many, by how hard the note
            // was struck, settling back as the brightness fades.
            if (i % kCoefEvery == 0) {
                const double cutoff = std::fmin(hz * (1.5 + 14.0 * v.velocity * v.bright),
                                                0.45 * sampleRate_);
                g = std::tan(3.14159265358979 * cutoff / sampleRate_);
            }
            v.bright *= brightMul_;

            double t2 = v.phase + 0.5;
            if (t2 >= 1.0) t2 -= 1.0;
            const double sq = (v.phase < 0.5 ? 1.0 : -1.0) + polyBlep(v.phase, dt) - polyBlep(t2, dt);
            v.phase += dt;
            if (v.phase >= 1.0) v.phase -= 1.0;

            // A two-pole state-variable low-pass (trapezoidal, so stable at any
            // cutoff), taking the square's edges off.
            const double a1 = 1.0 / (1.0 + g * (g + k));
            const double v1 = a1 * (v.lp1 + g * (sq - v.lp2));
            const double v2 = v.lp2 + g * v1;
            v.lp1 = 2.0 * v1 - v.lp1;
            v.lp2 = 2.0 * v2 - v.lp2;

            left[i] += float(v2 * v.level * v.gain);
        }
    }

    // A gentle soft clip, so a big chord gets louder without wrapping.
    for (int i = 0; i < n; ++i) {
        left[i]  = std::tanh(left[i]);
        right[i] = left[i];
    }
}
